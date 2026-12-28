// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "arm64_host_gles.hpp"
#include "arm64_vertex_packing.hpp"
#include "lazy_shared_drain.hpp"
#include "lazy_shared_resident.hpp"

#include "foundation/address_space64.hpp"
#include "foundation/cpu64.hpp"
#include "foundation/output.hpp"
#include "graphics/gles_rasterizer.hpp"
#include "graphics/gles_renderer.hpp"
#include "kernel/arm64_display_resources.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <span>
#include <stdexcept>
#include <utility>

namespace ilemu::runtime_detail {
namespace {
    using namespace gles_abi;
    // Leave at least 96 slots of the 256-command FIFO for barriers,
    // readbacks, flushes and other tasks. Independent byte caps still apply.
    constexpr unsigned private_limit = 64, deferred_limit = 96, batch_limit = 64;
    static_assert(batch_limit <= deferred_limit && private_limit + deferred_limit <= 160);
    std::atomic<unsigned> active_private {}, active_deferred {};

    bool reserve_ticket(std::atomic<unsigned>& count, unsigned limit)
    {
        auto n = count.load(std::memory_order_relaxed);
        while (n < limit) {
            if (count.compare_exchange_weak(n, n + 1, std::memory_order_relaxed))
                return true;
        }
        return false;
    }

    // A lower-PID waiter may already have polled this epoch before the
    // owner releases its result. Only a full pipeline needs another wake.
    void release_tickets(std::atomic<unsigned>& count, unsigned limit, unsigned n = 1)
    {
        if (n && count.fetch_sub(n, std::memory_order_relaxed) == limit)
            notify_gles_capacity_available();
    }

    // Wrappers may span several physical publications. The ordinary owned
    // surface needs only a single check, independent of its page count.
    template<class Predicate>
    bool any_surface_gate(const SurfaceStore::SharedPages& surface, Predicate matches)
    {
        if (auto* gate = SurfaceStore::shared_page_publication_gate(surface))
            return matches(*gate);
        for (const auto& page : surface.pages) {
            auto* gate = page ? page->surface_publication_gate() : nullptr;
            if (gate && matches(*gate))
                return true;
        }
        return false;
    }

    bool swap_blocks_write(const SurfaceStore::SharedPages& pages)
    {
        return any_surface_gate(pages, [](auto& gate) { return gate.swap_blocks_writer(); });
    }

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

    // Staging never crosses the FIFO. Recycle small client vectors after
    // snapshotting, but not their sampler references or large guest uploads.
    // A slow continuation takes the vectors by move and owns them instead.
    struct DrawScratch {
        std::vector<GlesProgramDraw::Attribute> attributes;
        std::array<std::vector<std::byte>, maximum_vertex_attributes> clients;
        std::vector<std::uint16_t> indices;
        std::vector<GlesProgramDraw::ResidentSample> resident;
        std::vector<GlesProgramDraw::FeedbackSample> feedback;
        std::vector<GlesProgramDraw::DeferredSample> deferred;
    };

    struct RecycleDraw {
        GlesProgramDraw& draw;
        DrawScratch& scratch;
        RecycleDraw(GlesProgramDraw& packet, DrawScratch& storage) : draw(packet), scratch(storage)
        {
            draw.attributes.swap(scratch.attributes);
            draw.indices.swap(scratch.indices);
            draw.resident_samples.swap(scratch.resident);
            draw.feedback_samples.swap(scratch.feedback);
            draw.deferred_samples.swap(scratch.deferred);
        }
        ~RecycleDraw()
        {
            draw.resident_samples.clear();
            draw.feedback_samples.clear();
            draw.deferred_samples.clear();
            draw.resident_samples.swap(scratch.resident);
            draw.feedback_samples.swap(scratch.feedback);
            draw.deferred_samples.swap(scratch.deferred);
            draw.indices.clear();
            if (draw.indices.capacity() <= 32768)
                draw.indices.swap(scratch.indices);
            for (auto& attribute : draw.attributes) {
                if (attribute.location < scratch.clients.size() && !attribute.client.empty() &&
                    attribute.client.capacity() <= 64 * 1024)
                    attribute.client.swap(scratch.clients[attribute.location]);
            }
            draw.attributes.clear();
            if (draw.attributes.capacity() <= 2 * maximum_vertex_attributes)
                draw.attributes.swap(scratch.attributes);
        }
    };

    template <typename T>
    std::optional<T> read_resident(const AddressSpace64& memory, std::uint64_t address)
    {
        T value { };
        if (!memory.copy_resident(address, std::as_writable_bytes(std::span { &value, 1 })))
            return std::nullopt;
        return value;
    }

    bool mipmap_complete(const GlesResourceStore::Texture* texture,
        std::uint32_t width, std::uint32_t height, std::uint32_t format)
    {
        if (!std::has_single_bit(width) || !std::has_single_bit(height))
            return false;
        for (std::uint32_t level = 1; width > 1 || height > 1; ++level) {
            width = std::max(1U, width / 2U);
            height = std::max(1U, height / 2U);
            if (!texture)
                return false;
            const auto image = texture->levels.find(level);
            if (image == texture->levels.end() || image->second.width != width ||
                image->second.height != height || image->second.internal_format != format)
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

const Arm64HostGles::Sharegroup::DrawLayout& Arm64HostGles::Sharegroup::draw_layout(
    std::uint32_t name, const GlesProgramState::Program& program)
{
    auto& cached = layouts[name % layouts.size()];
    if (cached.name == name && cached.locations == program.uniform_locations.size())
        return cached;
    DrawLayout layout;
    layout.name = name;
    layout.locations = program.uniform_locations.size();
    for (const auto& uniform : program.active_uniforms) {
        if (uniform.type != sampler_2d && uniform.type != sampler_cube)
            continue;
        auto base = std::string_view { uniform.name };
        if (base.ends_with("[0]"))
            base.remove_suffix(3);
        const auto assigned = program.uniform_locations.find(base);
        layout.samplers.push_back({ uniform.type, uniform.size,
            assigned == program.uniform_locations.end() ? std::nullopt : std::optional { assigned->second } });
    }
    layout.attributes.reserve(program.attributes.size());
    for (const auto& [_, location] : program.attributes)
        layout.attributes.push_back(location);
    cached = std::move(layout);
    return cached;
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
            record_gpu_failure(context);
        }
        return true;
    } };
    // Completion can fall in a different perf window, including a call
    // parked before instrumentation started.
    host_call_->phase = dispatch_phase_;
    host_call_->operation = dispatch_operation_;
}

bool Arm64HostGles::continuation_ready(const std::shared_ptr<GlesWorkResult>& result)
{
    if (!result)
        return false; // Admission pressure can change on any completion.
    if (result->ready())
        return true;
    host_call_->blocked_on = result->completion();
    return false;
}

bool Arm64HostGles::initialize_programs(Context& context, std::uint32_t thread)
{
    auto& group = sharegroups_.at(context.sharegroup);
    if (!programmable_slots_ || !renderer_ || !renderer_->accelerated() ||
        group.probed_programs)
        return false;
    reap_completed_pipelined_work();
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
    reap_completed_pipelined_work();
    auto* program = group.programs.program(name);
    if (!program || !program->delete_pending ||
        std::ranges::any_of(contexts_, [&](const auto& item) {
            return item.second.sharegroup == context.sharegroup && item.second.program == name;
        }))
        return;
    group.forget_layout(name);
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
    Context& context, Gl operation, std::uint32_t thread, Arm64DisplayResources& display)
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

    // Uniform arguments are locations, not shader or program names.
    switch (operation) {
    case Gl::Uniform1i: {
        if (i(1) == -1)
            return;
        auto* current = objects.program(context.program);
        const auto* reflected = current && current->linked ? current->reflection(i(1)) : nullptr;
        if (!reflected || (reflected->array && (reflected->element != 0 ||
                reflected->size != 1 || reflected->type != sampler_2d)))
            return error(invalid_operation);
        const auto type = reflected->type;
        if (type != sampler_2d && type != sampler_cube && type != int_type && type != bool_type)
            return error(invalid_operation);
        if ((type == sampler_2d || type == sampler_cube) &&
            (i(2) < 0 || u(2) >= programmable_texture_unit_count))
            return error(invalid_value);
        auto& value = current->uniforms.at(i(1));
        if (value.integer == i(2))
            return;
        value.integers.resize(1);
        if (group.worker)
            group.worker->invalidate_uniforms(context.program);
        value.integers.front() = i(2);
        value.integer = i(2);
        value.count = 1;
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
        auto* uniform = current->reflection(i(1));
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
            !matches_type(uniform->type))
            return error(invalid_operation);
        const auto count = std::min(requested, uniform->size - uniform->element);
        if (!count)
            return;
        const auto components = matrix == float_mat3 ? 9U
            : matrix == float_mat4 ? 16U : vectors;
        std::array<float, 16> local_values;
        std::span<const float> values;
        if (inline_vector) {
            // The context is inserted in X0. The four GLfloat arguments
            // still occupy S0 through S3, independent of integer registers.
            for (std::size_t component = 0; component < 4; ++component) {
                local_values[component] = std::bit_cast<float>(
                    static_cast<std::uint32_t>(cpu.v[component][0]));
            }
            values = std::span { local_values }.first<4>();
        } else {
            const auto length = std::size_t { count } * components;
            std::span<float> upload = local_values;
            if (length > upload.size()) {
                group.uniform_scratch.resize(length);
                upload = group.uniform_scratch;
            }
            upload = upload.first(length);
            const auto address = cpu.x[matrix ? 4 : 3];
            if (!address || !memory.copy_out(address, std::as_writable_bytes(upload)))
                return error(invalid_operation);
            values = upload;
        }
        // Preserve location numbering when an element was queried before
        // its base. Only a successful upload creates the implicit base.
        const auto element = uniform->element;
        auto base = uniform->base_location;
        if (base < 0) {
            if (group.worker)
                group.worker->invalidate_uniforms(context.program);
            const std::string_view indexed = current->uniforms.at(i(1)).name;
            base = current->remember_reflected_location(indexed.substr(0, indexed.rfind('[')),
                uniform->type, uniform->size, 0, true);
            if (base < 0)
                return error(out_of_memory);
            current->reflection(i(1))->base_location = base;
        }
        auto& destination = current->uniforms.at(base);
        const auto offset = element * components;
        // Preserve signed zeros and NaN payloads across repeated uploads.
        if (destination.values.size() >= offset + values.size() && !destination.integer &&
            std::memcmp(destination.values.data() + offset, values.data(), values.size_bytes()) == 0)
            return;
        if (group.worker)
            group.worker->invalidate_uniforms(context.program);
        destination.write_floats(values, offset);
        return;
    }
    default:
        break;
    }

    const auto name = u(1);
    const auto priority = context.parameters.at(eagl_gli::context_priority);
    auto* shader = objects.shader(name);
    auto* program = objects.program(name);
    switch (operation) {
    case Gl::TexSubImage2D: {
        if (u(1) != texture_2d)
            return error(invalid_enum);
        const auto& texture = context.bindings()[0];
        const auto level = u(2);
        if (level >= std::bit_width(maximum_texture_dimension) ||
            i(3) < 0 || i(4) < 0 || i(5) < 0 || i(6) < 0 ||
            cpu.sp > AddressSpace64::user_address_end - 16U)
            return error(invalid_value);
        if (!texture)
            return error(invalid_operation);
        const auto* mip = group.sampled_textures.texture(texture->name);
        const auto& image = texture->storage;
        if (level ? !mip || !mip->levels.contains(level) : !image)
            return error(invalid_operation);
        const auto width = level ? mip->levels.at(level).width : image->width;
        const auto height = level ? mip->levels.at(level).height : image->height;
        const auto format = level ? mip->levels.at(level).internal_format
            : image->iosurface ? rgba : image->internal_format;
        if (u(3) + u(5) > width || u(4) + u(6) > height)
            return error(invalid_value);
        if (!u(5) || !u(6))
            return;
        if (!level && image->iosurface && wait_before_surface_write(context, thread, image))
            return;
        const auto type = memory.read32(cpu.sp);
        const auto input = memory.read64(cpu.sp + 8U);
        if (!type || !input || !*input)
            return error(invalid_value);
        std::vector<std::uint32_t> pixels;
        const auto result = unpack_gles_texture_2d(memory, u(5), u(6), format, u(7),
            *type, *input, context.unpack, context.unpack_layout_explicit, pixels);
        if (result != no_error)
            return error(result);
        if (level) {
            const auto previous = mip->levels.at(level).pixels();
            std::vector<std::uint32_t> updated(previous.begin(), previous.end());
            for (std::uint32_t row = 0; row < u(6); ++row)
                std::copy_n(pixels.data() + row * u(5), u(5),
                    updated.data() + (row + u(4)) * width + u(3));
            const auto status = group.sampled_textures.define_texture_2d(texture->name,
                level, format, width, height, std::move(updated));
            if (status != no_error)
                return error(status);
            return;
        }
        HostRectangle area { i(3), i(4), u(5), u(6) };
        if (!image->inverted_vertical) {
            area.y = static_cast<std::int32_t>(height - u(4) - u(6));
            for (std::uint32_t row = 0; row < area.height / 2; ++row) {
                auto* first = pixels.data() + row * area.width;
                std::swap_ranges(first, first + area.width,
                    pixels.data() + (area.height - 1 - row) * area.width);
            }
        }
        if (image->iosurface) {
            if (!display.write_retained_surface_argb(*image->iosurface, pixels, area,
                    {}, SurfaceStore::ArgbSource::Rectangle))
                return record_gpu_failure(context);
        } else if (width == area.width && height == area.height) {
            image->target->replace_cpu(std::move(pixels));
        } else {
            // Preserve untouched texels when the CPU copy is behind the GPU.
            if (image->target->generations().gpu_newer()) {
                const Arm64Timer read { Arm64Phase::Readback, true };
                if (!renderer_->map_cpu(*image->target, true))
                    return record_gpu_failure(context);
            }
            image->target->replace_cpu_region(area, pixels);
        }
        image->private_writer.reset();
        return;
    }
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
        if (!publish_image(texture->storage))
            return record_gpu_failure(context);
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
        reap_completed_pipelined_work();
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
                    record_gpu_failure(context);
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
        reap_completed_pipelined_work();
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
                group.forget_layout(name);
                destination.linked = ticket->completion->succeeded() && result.linked;
                destination.native_execution = destination.linked;
                destination.deferred_cpu_compatible = destination.linked && result.deferred_cpu_compatible;
                destination.attributes = std::move(result.attributes);
                destination.active_attributes = std::move(result.active_attributes);
                destination.active_uniforms = std::move(result.active_uniforms);
                destination.info_log = std::move(result.log);
                destination.uniform_locations.clear();
                destination.uniforms.clear();
                destination.reflected_locations.clear();
                if (!ticket->completion->succeeded())
                    record_gpu_failure(context);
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
            const auto type = uniform->variable.type;
            const auto size = uniform->variable.size;
            const auto before = program->uniform_locations.size();
            const auto location = program->remember_reflected_location(
                uniform->base, type, size, uniform->element, uniform->array);
            if (group.worker && program->uniform_locations.size() != before)
                group.worker->invalidate_uniforms(name);
            // Reserve without changing the visible length or the default
            // value. Array elements share storage in the base location.
            if (location >= 0 && !uniform->element) {
                // This location is already published. Leave allocation to
                // the actual upload if speculative reservation fails.
                try {
                    auto& value = program->uniforms.at(location);
                    if (type == sampler_2d || type == sampler_cube || type == int_type || type == bool_type) {
                        value.integers.reserve(1);
                    } else {
                        const auto width = type == float_mat4 ? 16U : type == float_mat3 ? 9U :
                            type >= float_vec2 && type <= float_vec4 ? type - float_vec2 + 2U :
                            type >= bool_vec2 && type <= bool_vec4 ? type - bool_vec2 + 2U : 0U;
                        const auto length = std::size_t { size } * width;
                        if (length <= GlesProgramState::maximum_uniform_components) {
                            value.values.reserve(length);
                            if (length > 16)
                                group.uniform_scratch.reserve(length);
                        }
                    }
                } catch (const std::bad_alloc&) {
                } catch (const std::length_error&) {
                }
            }
            cpu.x[0] = static_cast<std::uint32_t>(location);
        }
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
    if (!texture.storage || !texture.storage->has_color())
        return false;
    auto& image = *texture.storage;
    if (image.private_writer && !image.private_writer->succeeded())
        return false;
    auto& resources = group.sampled_textures;
    resources.ensure_texture(texture.name);
    auto& destination = *resources.texture(texture.name);
    const auto internal_format = image.iosurface ? rgba : image.internal_format;
    const auto level = destination.levels.find(0);
    const auto level_has_shape = [&] {
        return level != destination.levels.end() &&
            level->second.width == image.width && level->second.height == image.height &&
            level->second.internal_format == internal_format;
    };
    const auto matches = [&](std::span<const std::uint32_t> pixels) {
        return level_has_shape() && std::ranges::equal(level->second.pixels(), pixels);
    };
    const auto define = [&](std::vector<std::uint32_t> pixels) {
        const Arm64Timer upload { Arm64Phase::Upload, true };
        return resources.define_texture_2d(texture.name, 0, internal_format,
            image.width, image.height, std::move(pixels)) == no_error;
    };
    const auto pixel_count = std::size_t { image.width } * image.height;
    const auto reversed_rows = [&](std::span<const std::uint32_t> pixels, const auto& read) {
        for (std::uint32_t row = 0; row < image.height; ++row) {
            const auto source = pixels.subspan(
                std::size_t { image.height - row - 1U } * image.width, image.width);
            if (!read(row, source))
                return false;
        }
        return true;
    };
    const auto refresh_level = [&] {
        if (!image.iosurface) {
            auto mapping = image.target->try_map_current_cpu(false,
                PerfCpuMapReason::SoftwareFallback);
            if (mapping) {
                // The read lock covers the generation and texels. A pending
                // or failed writer and a GPU-newer surface need the capture
                // path below. Equal generations also make the CPU copy current.
                if (level_has_shape() &&
                    image.sampled_cpu_generation == mapping->generation() &&
                    image.sampled_level_revision == level->second.revision)
                    return true;
                const std::span<const std::uint32_t> pixels =
                    std::as_const(*mapping).frame().pixels;
                if (pixels.size() != pixel_count)
                    return false;
                std::optional<std::vector<std::uint32_t>> replacement;
                if (image.inverted_vertical) {
                    if (!matches(pixels))
                        replacement.emplace(pixels.begin(), pixels.end());
                } else {
                    const auto previous = level_has_shape()
                        ? level->second.pixels() : std::span<const std::uint32_t> { };
                    if (previous.size() != pixel_count ||
                        !reversed_rows(pixels, [&](std::uint32_t row, auto source) {
                            return std::ranges::equal(source, previous.subspan(
                                std::size_t { row } * image.width, image.width));
                        })) {
                        auto& flipped = replacement.emplace();
                        flipped.reserve(pixel_count);
                        reversed_rows(pixels, [&](std::uint32_t, auto source) {
                            flipped.insert(flipped.end(), source.begin(), source.end());
                            return true;
                        });
                    }
                }
                const auto generation = mapping->generation();
                mapping.reset();
                if (replacement && !define(std::move(*replacement)))
                    return false;
                image.sampled_cpu_generation = generation;
                image.sampled_level_revision = destination.levels.at(0).revision;
                return true;
            }
        }
        // A deferred draw has no CPU generation until published. Drain it
        // before checking the stamp and exclude new reservations through capture.
        SurfaceCpuAccessSet access;
        auto* gate = image.iosurface
            ? SurfaceStore::shared_page_publication_gate(*image.iosurface) : nullptr;
        if (image.iosurface && !SurfaceStore::pin_shared_argb_access(*image.iosurface, access))
            return false;
        auto* tracker = gate ? SurfaceStore::shared_page_tracker(*image.iosurface) : nullptr;
        const auto generation = tracker && tracker->usable() ? tracker->generation() : std::nullopt;
        const auto publication = image.iosurface
            ? image.iosurface->mapping.metadata.provenance.publication_sequence : 0;
        // Wrapped guest buffers can overlap multiple owners. share_pages()
        // enables physical write counters for every alias, but installing a
        // new owner tracker would hide writes from the original publication.
        const auto page_version = [](const auto& page) -> std::optional<std::uint64_t> {
            if (!page || page->file_backed() || !page->shared_write_tracking_enabled())
                return std::nullopt;
            const auto lock = page->lock_instruction_read();
            if (auto* owner = page->surface_tracker(); owner && !owner->usable())
                return std::nullopt;
            return page->shared_write_generation();
        };
        const auto pages_current = [&](const auto& stamps) {
            return image.iosurface && !stamps.empty() &&
                std::ranges::equal(image.iosurface->pages, stamps,
                    [&](const auto& page, auto stamp) { return page_version(page) == stamp; });
        };
        if (level_has_shape() && image.sampled_iosurface_publication == publication &&
            image.sampled_level_revision == level->second.revision &&
            image.sampled_iosurface_inverted == image.inverted_vertical &&
            (generation ? image.sampled_iosurface_generation == generation
                        : !tracker && pages_current(image.sampled_page_generations)))
            return true;

        std::vector<std::uint64_t> stamps;
        if (image.iosurface && !tracker) {
            stamps.reserve(image.iosurface->pages.size());
            for (const auto& page : image.iosurface->pages) {
                const auto version = page_version(page);
                if (!version) {
                    stamps.clear();
                    break;
                }
                stamps.push_back(*version);
            }
        }
        const auto cached = generation
            ? SurfaceStore::find_published_argb_frame(*image.iosurface, *generation) : nullptr;
        if (cached && (cached->width != image.width || cached->height != image.height))
            return false;
        if (cached && image.inverted_vertical) {
            if (resources.define_texture_2d(texture.name, 0, internal_format, image.width,
                    image.height, std::shared_ptr<const std::vector<std::uint32_t>> {
                        cached, &cached->pixels }) != no_error)
                return false;
        } else if (cached) {
            std::vector<std::uint32_t> flipped;
            flipped.reserve(pixel_count);
            reversed_rows(cached->pixels, [&](std::uint32_t, auto source) {
                flipped.insert(flipped.end(), source.begin(), source.end());
                return true;
            });
            if (!define(std::move(flipped)))
                return false;
        } else {
            const Arm64Timer read { Arm64Phase::Readback, true };
            DisplayFrame frame;
            if (image.iosurface) {
                auto data = SurfaceStore::read_shared_argb(*image.iosurface);
                if (!data)
                    return false;
                frame.pixels = std::move(*data);
            } else if (!renderer_->read_surface(*image.target, frame)) {
                return false;
            }
            if (frame.pixels.size() != pixel_count)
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
            if (!matches(frame.pixels) && !define(std::move(frame.pixels)))
                return false;
        }
        // Never stamp a capture spanning an alias write. Private GPU
        // captures still need a current CPU mapping to prove their generation.
        if ((generation && tracker->usable() && tracker->generation() == generation &&
                tracker->publication() == publication) || pages_current(stamps)) {
            image.sampled_page_generations = std::move(stamps);
            image.sampled_iosurface_generation = generation;
            image.sampled_iosurface_publication = publication;
            image.sampled_level_revision = destination.levels.at(0).revision;
            image.sampled_iosurface_inverted = image.inverted_vertical;
        }
        return true;
    };

    if (!refresh_level())
        return false;
    destination.min_filter = texture.sampler.min_filter;
    destination.mag_filter = texture.sampler.mag_filter;
    destination.wrap_s = texture.sampler.wrap_s;
    destination.wrap_t = texture.sampler.wrap_t;
    return true;
}

struct Arm64HostGles::LazySharedBatch {
    LazySharedBatch(const std::shared_ptr<Storage>& destination,
        const std::shared_ptr<GlesProgramWorker>& producer, const Context* producer_context,
        std::shared_ptr<const DisplayFrame> cpu_baseline, SurfacePublicationGate* backing_gate)
        : storage(destination), worker_owner(producer), context(producer_context),
          baseline(std::move(cpu_baseline)),
          empty_baseline(std::make_shared<DisplayFrame>(
              DisplayFrame { destination->width, destination->height, 0U, {} })),
          gate(backing_gate),
          inverted(destination->inverted_vertical), context_id(producer_context->id), error(producer_context->error)
    {
    }

    std::shared_ptr<Storage> storage;
    std::shared_ptr<GlesProgramWorker> worker_owner;
    const Context* context;
    std::shared_ptr<const DisplayFrame> baseline;
    std::shared_ptr<const DisplayFrame> empty_baseline;
    SurfacePublicationGate* gate;
    const bool inverted;
    std::optional<std::uint64_t> cpu_generation;
    std::uint64_t last_used {}; // Protected by the stream mutex.
    std::uint64_t depth_generation {};
    std::atomic<std::uint64_t> last_sequence {};
    const std::uint64_t context_id;
    std::weak_ptr<ErrorState> error;
    struct Entry {
        std::shared_ptr<LazyDrawReceipt> receipt;
        std::uint64_t context_id;
        bool asynchronous;
        std::uint64_t error_sequence {};
    };
    // Gate callbacks never take the stream mutex. A CPU observer and the
    // serial guest dispatcher may both reap the same FIFO concurrently.
    std::mutex ledger_mutex;
    std::deque<Entry> unsettled;
    // An exact cross-worker overwrite owns the old native image until
    // execution commits. Any unsuccessful transfer publishes the old image.
    std::shared_ptr<LazySharedBatch> rollback_image;
    bool superseded {}; // stream mutex
    std::uint64_t last_drawn_sequence {}, failed_sequence {}, publication_order {};
    bool batch_failed {}, batch_rejected {};

    ~LazySharedBatch()
    {
        release_tickets(active_deferred, deferred_limit, static_cast<unsigned>(unsettled.size()));
    }

    void pop()
    {
        unsettled.pop_front();
        release_tickets(active_deferred, deferred_limit);
    }

    void settle_locked()
    {
        while (!unsettled.empty()) {
            const auto& entry = unsettled.front();
            const auto& result = entry.receipt->ticket->completion;
            if (!result->ready())
                break;
            const auto status = entry.receipt->settle();
            if (rollback_image && status == GlesDeferredDrawStatus::Drawn) {
                rollback_image->published.store(true, std::memory_order_release);
                rollback_image.reset();
            }
            if (status == GlesDeferredDrawStatus::Drawn || status == GlesDeferredDrawStatus::CpuDrawn) {
                confirmed.store(status == GlesDeferredDrawStatus::Drawn, std::memory_order_release);
                last_drawn_sequence = result->sequence();
            } else {
                if (status == GlesDeferredDrawStatus::Failed) {
                    batch_failed = true;
                    failed_sequence = result->sequence();
                } else {
                    batch_rejected = true;
                }
                // A synchronous rejection still has its ordinary CPU retry.
                if (entry.asynchronous || status == GlesDeferredDrawStatus::Failed) {
                    if (auto slot = error.lock(); slot && entry.context_id == context_id)
                        slot->record_gpu_failure(entry.error_sequence);
                }
            }
            pop();
        }
    }

    bool settle_ready()
    {
        const std::lock_guard lock(ledger_mutex);
        settle_locked();
        return unsettled.empty();
    }

    std::shared_ptr<const GlesWorkCompletion> pending_tail()
    {
        const std::lock_guard lock(ledger_mutex);
        settle_locked();
        return unsettled.empty() ? nullptr : unsettled.back().receipt->ticket->completion->completion();
    }

    // Only a gate with exclusive publication authority may block here.
    // Its frozen ledger cannot acquire another entry during the drain.
    void settle_all()
    {
        std::unique_lock lock(ledger_mutex);
        settle_locked();
        if (!unsettled.empty()) {
            auto tail = unsettled.back().receipt->ticket->completion;
            lock.unlock();
            wait_for_lazy_ticket(*tail);
            lock.lock();
            settle_locked();
        }
    }

    bool healthy()
    {
        const std::lock_guard lock(ledger_mutex);
        return !batch_failed && !batch_rejected;
    }

    // A queued clear chain checks its exact native predecessor on the FIFO.
    // A shader bootstrap may instead end in a CPU image or no write at all.
    bool shader_bootstrap {};
    std::atomic<bool> confirmed {};
    std::atomic<bool> published {};
    std::atomic<bool> cleanup_failed {}, publication_failed {};
    // Written under the draw reservation, consumed exclusively by the gate.
    std::shared_ptr<GlesValueResult<HostRectangle>> swap_readback;
    // The serial dispatcher polls only the status, never the pixel payload.
    std::shared_ptr<const GlesWorkCompletion> swap_completion;
};

struct Arm64HostGles::LazySharedStream {
    // Bound the number of resident unpublished attachments independently.
    static constexpr std::size_t max_pending_batches = 16;
    std::uint64_t sequence {};
    std::mutex mutex;
    std::map<const GlesProgramWorker*, std::shared_ptr<LazySharedBatch>> active;

    std::shared_ptr<LazySharedBatch> current(const GlesProgramWorker* worker) const
    {
        auto it = active.find(worker);
        return it == active.end() ? nullptr : it->second;
    }

    // Keep the batch visible and alive while the gate waits on the render FIFO.
    bool drain(std::unique_lock<std::mutex>& lock, std::shared_ptr<LazySharedBatch> batch)
    {
        lock.unlock();
        const bool ok = bool(batch->gate->cpu_access());
        lock.lock();
        batch->settle_ready();
        const auto* worker = batch->worker_owner.get();
        if (current(worker) == batch)
            active.erase(worker);
        if (!ok)
            std::fprintf(stderr, "Deferred IOSurface publication failed (surface %u%s)\n",
                batch->storage->iosurface->mapping.metadata.id,
                batch->cleanup_failed.load(std::memory_order_acquire) ? ", GPU cleanup failed" : "");
        return ok;
    }

    bool make_room(std::unique_lock<std::mutex>& lock, const GlesProgramWorker* worker,
        const GlesProgramDraw& draw)
    {
        while (active.size() >= max_pending_batches) {
            std::erase_if(active, [](const auto& item) {
                return !item.second || item.second->published.load(std::memory_order_acquire);
            });
            if (active.size() < max_pending_batches)
                break;
            std::shared_ptr<LazySharedBatch> oldest;
            for (const auto& [owner, batch] : active) {
                if (owner != worker && (!oldest || batch->last_used < oldest->last_used) &&
                    !owner->sampled_by(draw))
                    oldest = batch;
            }
            if (!oldest)
                return false; // Use ordinary output if all candidates are inputs.
            drain(lock, std::move(oldest));
        }
        return true;
    }
    // False means FIFO backpressure. A null receipt on success leaves the
    // caller free to take its synchronized CPU fallback.
    bool submit(Sharegroup& group, Context& context, const std::shared_ptr<Storage>& target,
        const GlesProgramDraw& draw, const GlesRasterState& raster,
        const std::shared_ptr<const DisplayFrame>& lazy_baseline,
        std::shared_ptr<LazySharedBatch>& lazy_batch, SurfacePublicationGate* gate,
        GuestSurfaceWriteTracker* tracker, std::optional<std::uint64_t> surface_generation,
        std::uint64_t lazy_previous, const std::shared_ptr<std::atomic<std::uint32_t>>& seed,
        const std::shared_ptr<GlesProgramWorker::PreparedDraw>& prepared,
        std::shared_ptr<LazyDrawReceipt>& receipt, bool asynchronous = false)
    {
        auto next = std::make_shared<LazyDrawReceipt>();
        next->seed = seed;
        // A regular resident sequence can be used to skip upload,
        // but only an inherited draw belongs to the deferred ROI.
        next->prior_sequence = lazy_batch ? lazy_previous : 0;
        std::unique_lock lock(mutex);
        if ((lazy_batch || make_room(lock, group.worker.get(), draw)) &&
            current(group.worker.get()) == lazy_batch) {
            using Gate = SurfacePublicationGate;
            auto batch = lazy_batch;
            if (!batch) {
                batch = std::make_shared<LazySharedBatch>(target, group.worker,
                    &context, lazy_baseline, gate);
                batch->cpu_generation = surface_generation;
            }
            const auto width = target->width;
            const auto height = target->height;
            const auto key = target->key;
            Gate::Drain drain = [weak_batch = std::weak_ptr(batch), width, height]
                (const Gate::Publication& authority) {
                    const auto active = weak_batch.lock();
                    if (!active)
                        return false;
                    bool ok = false;
                    bool cleanup_failed = false;
                    std::uint64_t published_sequence = 0;
                    const auto& shared = *active->storage->iosurface;
                    try {
                        const Arm64Timer sync { Arm64Phase::Readback, true };
                        active->settle_all();
                        if (active->rollback_image && active->failed_sequence) {
                            // Discard only the failed destination. Cleanup of
                            // this backend cannot invalidate the old image.
                            static_cast<void>(drain_lazy_shared_draw(0, active->failed_sequence,
                                *active->worker_owner, active->storage->key, shared, width, height,
                                authority, &cleanup_failed));
                        }
                        const auto& source = active->rollback_image ? active->rollback_image : active;
                        ok = drain_lazy_shared_draw(source->last_drawn_sequence,
                            source->failed_sequence, *source->worker_owner, source->storage->key,
                            shared, width, height, authority, &cleanup_failed, &published_sequence,
                            std::move(source->swap_readback));
                        if (active->rollback_image) {
                            source->published.store(ok, std::memory_order_release);
                            published_sequence = 0; // Never associate the rollback image with the new key.
                        }
                    } catch (...) {
                        // The gate fails closed for every observer.
                    }
                    // A CPU retry publishes pixels but has no resident EGL version.
                    if (ok && published_sequence && active->confirmed.load(std::memory_order_acquire)) {
                        try {
                            auto* backing_tracker = SurfaceStore::shared_page_tracker(shared);
                            if (backing_tracker &&
                                SurfaceStore::shared_page_publication_gate(shared) == active->gate) {
                                // The draining gate still excludes every tracked CPU observer.
                                // Record the post-scatter version before it becomes visible.
                                const auto generation = backing_tracker->generation();
                                if (generation) {
                                    lazy_shared_resident::hints().remember(
                                        { active->storage, active->worker_owner, active->context,
                                            active->gate, backing_tracker->publication(),
                                            active->inverted }, *generation, published_sequence);
                                }
                            }
                        } catch (...) {
                            // An unavailable optional hint cannot fail a real publication.
                        }
                    }
                    // A CPU observer can trigger a failed readback without
                    // executing another GL call in the producer context.
                    if (!ok) {
                        if (auto error = active->error.lock())
                            error->record_gpu_failure(active->publication_order);
                    }
                    active->cleanup_failed.store(cleanup_failed, std::memory_order_release);
                    active->publication_failed.store(!ok, std::memory_order_release);
                    active->published.store(ok, std::memory_order_release);
                    return ok;
                };
            const Gate::Key owner { key.owner, key.surface, reinterpret_cast<std::uintptr_t>(&context) };
            auto previous = owner;
            std::shared_ptr<LazySharedBatch> replaced;
            // Transfer only an exact, full-surface overwrite. A different
            // pitch, extent or subview needs the old contents published.
            if (draw.clear_argb && !raster.scissor_enabled && !lazy_batch &&
                std::ranges::all_of(raster.color_mask, [](bool bit) { return bit; })) {
                for (const auto& [worker, other] : active) {
                    if (!other || other->superseded || other->gate != gate || other->published.load() ||
                        worker == group.worker.get() || other->storage->width != width ||
                        other->storage->height != height ||
                        !SurfaceStore::same_argb_backing(*target->iosurface, *other->storage->iosurface))
                        continue;
                    // A rejected draw may still refer to an earlier sequence.
                    // Let its original drain resolve that case, or any failure.
                    if (!other->settle_ready()) {
                        // Return the exact producer to the clear continuation.
                        // Its outcome determines the rollback sequence.
                        lazy_batch = other;
                        return false;
                    }
                    if (!other->healthy())
                        return true;
                    replaced = other;
                    const auto old = other->storage->key;
                    previous = { old.owner, old.surface, reinterpret_cast<std::uintptr_t>(other->context) };
                    break;
                }
            }
            auto reservation = gate->try_begin_draw(previous,
                [&] { return tracker && tracker->usable() &&
                    surface_generation == tracker->generation(); });
            if (reservation &&
                reservation.inherits_pending() == bool(lazy_batch || replaced)) {
                std::unique_lock ledger(batch->ledger_mutex);
                batch->settle_locked();
                if (batch->batch_failed || batch->batch_rejected)
                    return true;
                if (batch->rollback_image || batch->unsettled.size() >= batch_limit ||
                    !reserve_ticket(active_deferred, deferred_limit))
                    return false;
                try {
                    batch->unsettled.push_back({ next, context.id, asynchronous });
                } catch (...) {
                    active_deferred.fetch_sub(1, std::memory_order_relaxed);
                    throw;
                }
                const auto rollback = [&] {
                    batch->unsettled.pop_back();
                    active_deferred.fetch_sub(1, std::memory_order_relaxed);
                    if (!lazy_batch)
                        active.erase(group.worker.get());
                };
                try {
                    active.try_emplace(group.worker.get());
                    if (replaced) {
                        const GlesProgramWorker::ReplacedAttachment old {
                            *replaced->worker_owner, replaced->storage->key, replaced->last_drawn_sequence };
                        next->ticket = group.worker->enqueue_deferred_cpu_draw(prepared, asynchronous, &old);
                    } else {
                        next->ticket = group.worker->enqueue_deferred_cpu_draw(prepared, asynchronous,
                            nullptr, !lazy_batch && !draw.clear_argb);
                    }
                } catch (...) {
                    rollback();
                    throw;
                }
                if (!next->ticket) {
                    rollback();
                    return false;
                }
                if (asynchronous && !lazy_batch) {
                    batch->depth_generation = draw.depth_generation;
                    batch->shader_bootstrap = !draw.clear_argb;
                }
                batch->publication_order = context.next_error_sequence++;
                batch->unsettled.back().error_sequence = batch->publication_order;
                if (replaced) {
                    replaced->superseded = true;
                    batch->rollback_image = std::move(replaced);
                }
                ledger.unlock();
                auto& slot = active.at(group.worker.get());
                // Never lease the previous attachment while a newer
                // accepted command is still waiting on the FIFO.
                batch->last_sequence.store(next->ticket->completion->sequence());
                batch->last_used = ++sequence;
                slot = batch;
                context.last_shared_write = target;
                lazy_batch = std::move(batch);
                reservation.accept(std::move(drain), owner);
                receipt = std::move(next);
            }
        }
        return true;
    }
};

Arm64HostGles::LazySharedStream& Arm64HostGles::lazy_shared_stream()
{
    // One host render FIFO per emulator process, shared by all guest tasks
    // and sharegroups. A backing's own gate still serializes its CPU aliases.
    static LazySharedStream stream;
    return stream;
}

bool Arm64HostGles::set_image_orientation(const std::shared_ptr<Storage>& image, bool inverted)
{
    if (image->inverted_vertical == inverted)
        return true;
    // Orientation belongs to a GL view. Only changing the actual producer
    // conflicts with continuing a pending batch in its original row order.
    auto& stream = lazy_shared_stream();
    std::unique_lock lock(stream.mutex);
    while (std::ranges::any_of(stream.active, [&](const auto& item) {
        const auto& batch = item.second;
        return batch && batch->storage == image && !batch->published.load(std::memory_order_acquire);
    })) {
        lock.unlock();
        if (!publish_image(image))
            return false;
        lock.lock();
    }
    image->inverted_vertical = inverted;
    image->sampled_level_revision = 0;
    return true;
}

bool Arm64HostGles::publish_image(const std::shared_ptr<Storage>& image)
{
    if (!image || !image->iosurface)
        return true;
    // The physical gates also cover partial wrappers and other GL contexts.
    SurfaceCpuAccessSet access;
    return SurfaceStore::pin_shared_argb_access(*image->iosurface, access);
}

bool Arm64HostGles::publish_context(const Context& context, bool failed_only)
{
    return drain_lazy_shared(nullptr, &context, failed_only);
}

bool Arm64HostGles::wait_before_surface_write(Context& context, std::uint32_t thread,
    const std::shared_ptr<Storage>& target)
{
    // Denying a deferred lease alone would still allow synchronous CPU
    // fallback to overwrite the image before its Mach signal.
    if (!swap_blocks_write(*target->iosurface))
        return false;
    wait_for_program(thread, context, [target] { return !swap_blocks_write(*target->iosurface); });
    host_call_->retry_instruction = true;
    return true;
}

Arm64HostGles::SwapPublication::~SwapPublication()
{
    if (reserved && producer->gate->release_swap())
        notify_gles_capacity_available();
}

void Arm64HostGles::SwapPublication::reserve(const Context& context)
{
    // One worker per context and one deferred slot per worker. Retain the
    // exact batch independently of registry eviction by a CPU observer.
    auto& stream = lazy_shared_stream();
    const std::lock_guard lock(stream.mutex);
    for (const auto& [_, batch] : stream.active) {
        if (!batch || batch->context != &context || batch->superseded || batch->published.load())
            continue;
        producer = batch;
        const auto key = batch->storage->key;
        reserved = batch->gate->reserve_swap(
            { key.owner, key.surface, reinterpret_cast<std::uintptr_t>(&context) });
        break;
    }
}

bool Arm64HostGles::SwapPublication::publish(const Context& context) const
{
    if (!publish_context(context))
        return false;
    if (producer)
        return !producer->publication_failed.load(std::memory_order_acquire);
    // A failed gate survives eviction of its batch and consumption of the
    // GL error. Only replacing the backing can make that image usable.
    const auto fb = context.framebuffers.find(context.framebuffer);
    auto image = fb == context.framebuffers.end() ? nullptr : fb->second.color_storage();
    if (!image || !image->iosurface)
        image = context.last_shared_write.lock();
    return !image || !image->iosurface ||
        !any_surface_gate(*image->iosurface, [](auto& gate) { return gate.failed(); });
}

std::shared_ptr<const GlesWorkCompletion> Arm64HostGles::SwapPublication::pending()
{
    // The reservation spans both waits. CPU observers may claim publication
    // in between, in which case their drain owns the readback exclusively.
    auto& batch = *producer;
    if (batch.swap_completion)
        return batch.swap_completion->ready() ? nullptr : batch.swap_completion;
    if (auto tail = batch.pending_tail())
        return tail;
    if (!batch.healthy() || !batch.confirmed.load(std::memory_order_acquire))
        return {}; // Preserve normal rejection, discard and rollback.
    const auto& image = *batch.storage;
    const auto key = image.key;
    auto reservation = batch.gate->try_begin_swap_readback(
        { key.owner, key.surface, reinterpret_cast<std::uintptr_t>(batch.context) });
    if (!reservation)
        return {};
    try {
        auto ticket = batch.worker_owner->enqueue_deferred_cpu_readback(
            key, batch.last_sequence.load(), image.width, image.height,
            GlesProgramWorker::ReadbackCredit::Ordinary);
        if (!ticket)
            return {};
        batch.swap_completion = ticket->completion->completion();
        batch.swap_readback = std::move(ticket);
        reservation.seal_for_readback();
        if (arm64_perf_detail)
            ++arm64_perf_detail->swap_readbacks;
        return batch.swap_completion->ready() ? nullptr : batch.swap_completion;
    } catch (const std::exception&) {
        // Admission failed before publication. The gate still owns the
        // original blocking drain and its independent emergency credit.
        return {};
    }
}

std::shared_ptr<GlesWorkResult> Arm64HostGles::enqueue_render_completion(Context& context)
{
    auto& group = sharegroups_.at(context.sharegroup);
    std::vector<std::shared_ptr<const GlesWorkCompletion>> dependencies;
    for (const auto& flush : context.program_flushes)
        dependencies.push_back(flush.first);
    for (const auto& entry : group.pending_private_draws)
        if (entry.context_id == context.id)
            dependencies.push_back(entry.result->completion());
    bool failed = false;
    if (group.worker) {
        auto& stream = lazy_shared_stream();
        const std::lock_guard lock(stream.mutex);
        const auto batch = stream.current(group.worker.get());
        if (batch && batch->context == &context) {
            const std::lock_guard ledger(batch->ledger_mutex);
            failed = batch->batch_failed || batch->batch_rejected || batch->publication_failed.load();
            for (const auto& entry : batch->unsettled)
                dependencies.push_back(entry.receipt->ticket->completion->completion());
        }
    }
    // Settlement may race the snapshot above, but a failed entry records
    // its error before it leaves the ledger. No later work is admitted yet.
    return GlesProgramWorker::enqueue_completion(group.worker.get(), renderer_,
        std::move(dependencies), failed || context.error->failed_work());
}

bool Arm64HostGles::drain_lazy_shared()
{
    return drain_lazy_shared(nullptr);
}

bool Arm64HostGles::drain_lazy_shared(const Storage* drawing_target,
    const Context* observing_context, bool failed_only, const GlesProgramWorker* worker)
{
    auto& stream = lazy_shared_stream();
    std::unique_lock lock(stream.mutex);
    bool ok = true;
    for (auto it = stream.active.begin(); it != stream.active.end();) {
        const auto current = it->second;
        if (!current || current->published.load(std::memory_order_acquire)) {
            it = stream.active.erase(it);
            continue;
        }
        if ((worker && it->first != worker) ||
            (observing_context && current->context != observing_context) ||
            (failed_only && !current->publication_failed.load(std::memory_order_acquire))) {
            ++it;
            continue;
        }
        if (!stream.drain(lock, current) && (!drawing_target || drawing_target == current->storage.get()))
            ok = false;
        // Draining released the mutex, so no iterator survives the wait.
        it = stream.active.begin();
    }
    return ok;
}

Arm64HostGles::~Arm64HostGles()
{
    for (auto& [_, group] : sharegroups_)
        settle_pending_private_sync(group);
    for (const auto& [_, context] : contexts_) {
        static_cast<void>(publish_context(context));
        lazy_shared_resident::discard_context(&context);
    }
}

bool Arm64HostGles::reserve_private_ticket()
{
    return reserve_ticket(active_private, private_limit);
}

void Arm64HostGles::reap_private(Sharegroup& group)
{
    auto& draws = group.pending_private_draws;
    while (!draws.empty() && draws.front().result->ready()) {
        auto& entry = draws.front();
        if (!entry.result->succeeded()) {
            if (auto issuer = contexts_.find(entry.context_id); issuer != contexts_.end())
                issuer->second.error->record_gpu_failure(entry.error_sequence);
        }
        draws.pop_front();
        release_tickets(active_private, private_limit);
    }
}

template<class Submit>
bool Arm64HostGles::pipeline_private(Sharegroup& group, Context& context,
    const std::shared_ptr<Storage>& target, Submit&& submit)
{
    if (!reserve_private_ticket())
        return false;
    auto& pending = group.pending_private_draws;
    const auto before = pending.size();
    try {
        pending.push_back({ context.id, target, {}, 0, group.worker });
        auto& entry = pending.back();
        entry.result = submit();
        if (entry.result) {
            entry.error_sequence = context.next_error_sequence++;
            pipeline_tail_ = entry.result->completion();
            if (target)
                target->private_writer = entry.result->completion();
            return true;
        }
        pending.pop_back();
    } catch (...) {
        if (pending.size() > before)
            pending.pop_back();
        active_private.fetch_sub(1, std::memory_order_relaxed);
        throw;
    }
    active_private.fetch_sub(1, std::memory_order_relaxed);
    return false;
}

void Arm64HostGles::queue_server_wait(Context& context, std::uint32_t thread,
    std::shared_ptr<const GlesWorkCompletion> completion)
{
    auto& group = sharegroups_.at(context.sharegroup);
    const auto submit = [completion = std::move(completion)] {
        return enqueue_gles_host_work(0, [completion](DisplayFrame&) {
            return completion->succeeded();
        });
    };
    const auto admit = [this, &group, &context, submit] {
        if (!pipeline_private(group, context, nullptr, submit))
            return false;
        context.server_wait = group.pending_private_draws.back().result->completion();
        return true;
    };
    if (!admit())
        wait_for_program(thread, context, admit);
}

void Arm64HostGles::clear_private(Context& context, std::uint32_t thread,
    const std::shared_ptr<Storage>& target, HostRectangle area, const GlesAttachmentClear& planes)
{
    reap_completed_pipelined_work();
    auto& group = sharegroups_.at(context.sharegroup);
    // No HostSurface mutation or generation reservation at admission. A
    // preceding resident sampler must still see its exact captured pixels.
    const auto submit = [renderer = renderer_, target, area, planes, color = context.color,
                            mask = context.color_mask] {
        return enqueue_gles_host_work(0, [=](DisplayFrame& result) {
            if (!planes.execute())
                return false;
            if (!target)
                return true;
            result.host_surface = target->target;
            if (std::ranges::all_of(mask, [](bool bit) { return bit; })) {
                auto encoder = renderer->create_command_encoder();
                return encoder && encoder->fill(target->target, area, color) && encoder->submit();
            }
            DisplayFrame frame;
            if (!renderer->read_surface(*target->target, frame))
                return false;
            const std::array box { area.x, area.y, static_cast<std::int32_t>(area.width),
                static_cast<std::int32_t>(area.height) };
            clear_gles_frame(frame, color, mask, box, true);
            target->target->replace_cpu(std::move(frame.pixels));
            return true;
        });
    };
    if (!pipeline_private(group, context, target, submit)) {
        // Backpressure is cooperative. Do not fall through to a CPU clear
        // that could overtake a queued reader or writer of this attachment.
        wait_for_program(thread, context, [this, &group, &context, target, submit] {
            return pipeline_private(group, context, target, submit);
        });
    }
}

void Arm64HostGles::reap_completed_pipelined_work()
{
    // All draw commands share one FIFO. Check the tail before scanning so
    // a completion racing this scan always leaves another poll armed.
    bool retiring_tail = false;
    if (pipeline_tail_) {
        auto tail = pipeline_tail_->lock();
        if (!tail || tail->ready()) {
            retiring_tail = true;
            pipeline_tail_.reset();
        }
    }
    if (active_private.load(std::memory_order_relaxed))
        for (auto& [_, group] : sharegroups_)
            reap_private(group);
    if (active_deferred.load(std::memory_order_relaxed)) {
        // All tasks scan the same deferred registry. Another submission
        // cannot retire work. A result becomes ready just before its epoch
        // advances, so always make the final scan when disarming a tail.
        static thread_local std::uint64_t last_scan {};
        const auto epoch = gles_completion_generation();
        if (!retiring_tail && last_scan == epoch)
            return;
        auto& stream = lazy_shared_stream();
        const std::lock_guard lock(stream.mutex);
        for (const auto& [_, batch] : stream.active)
            if (batch)
                batch->settle_ready();
        last_scan = epoch;
    }
}

bool Arm64HostGles::has_pending_deferred_draw(const Context& context) const
{
    const auto it = sharegroups_.find(context.sharegroup);
    if (it == sharegroups_.end() || !it->second.worker)
        return false;
    auto& stream = lazy_shared_stream();
    const std::lock_guard lock(stream.mutex);
    const auto batch = stream.current(it->second.worker.get());
    return batch && batch->context == &context &&
        (!batch->settle_ready() || !batch->healthy() || batch->publication_failed.load());
}

bool Arm64HostGles::settle_pending_deferred_flush(Context& context, std::uint32_t thread, bool wait)
{
    auto& flushes = context.program_flushes;
    while (!flushes.empty()) {
        const auto& [ticket, order] = flushes.front();
        if (!ticket->ready()) {
            if (!wait)
                break;
            const auto tail = flushes.back().first;
            wait_for_program(thread, context, [tail] { return tail->ready(); });
            host_call_->blocked_on = tail;
            return true;
        }
        if (!ticket->succeeded())
            context.error->record_gpu_failure(order);
        flushes.pop_front();
    }
    // With no outstanding receipts, all execution errors are already in
    // the issuer ledger. GetError still owns failed-publication cleanup.
    if (!wait && !active_deferred.load(std::memory_order_relaxed))
        return false;
    const auto it = sharegroups_.find(context.sharegroup);
    if (it == sharegroups_.end() || !it->second.worker)
        return false;
    auto& stream = lazy_shared_stream();
    std::shared_ptr<LazySharedBatch> batch;
    {
        const std::lock_guard lock(stream.mutex);
        batch = stream.current(it->second.worker.get());
    }
    if (!batch || batch->context != &context)
        return false;
    const bool ready = batch->settle_ready();
    if (!wait)
        return false;
    if (ready) {
        if (!batch->healthy() && !publish_context(context))
            record_gpu_failure(context);
        return false;
    }
    wait_for_program(thread, context, [batch] { return batch->settle_ready(); });
    host_call_->blocked_on = batch->pending_tail();
    return true;
}

bool Arm64HostGles::needs_private_barrier(AddressSpace64& memory, const Arm64State& cpu,
    Context& context, Sharegroup& group, Gl operation) const
{
    const auto bound = [&group](const auto& object) {
        return object && group.writing(object->storage.get());
    };
    const auto deleting = [&](const auto& objects) {
        const auto count = static_cast<std::int32_t>(cpu.x[1]);
        for (std::int32_t i = 0; i < count; ++i) {
            const auto name = memory.read32(cpu.x[2] + static_cast<std::uint64_t>(i) * 4);
            if (!name)
                break;
            if (auto it = objects.find(*name); it != objects.end() && bound(it->second))
                return true;
        }
        return false;
    };
    switch (operation) {
    case Gl::GetError:
    case Gl::Finish:
        return std::ranges::any_of(group.pending_private_draws,
            [&](const auto& entry) { return entry.context_id == context.id; });
    case Gl::FinishObjectApple:
        return true; // A named texture can have a different sharegroup issuer.
    case Gl::TexImage2D:
    case Gl::TexSubImage2D:
        return static_cast<std::uint32_t>(cpu.x[1]) == texture_2d && bound(context.bindings()[0]);
    case Gl::RenderbufferStorage:
    case Gl::RenderbufferStorageMultisample: {
        const auto it = group.renderbuffers.find(context.renderbuffer);
        return it != group.renderbuffers.end() && bound(it->second);
    }
    case Gl::DeleteTextures:
        return deleting(group.textures);
    case Gl::DeleteRenderbuffers:
        return deleting(group.renderbuffers);
    case Gl::ReadPixels: {
        const auto fb = context.framebuffers.find(context.framebuffer);
        return fb != context.framebuffers.end() && group.writing(fb->second.color_storage().get());
    }
    default:
        return false;
    }
}

bool Arm64HostGles::settle_pending_private_draw(Sharegroup& group, Context& context,
    std::uint32_t thread, bool issuer_only)
{
    reap_private(group);
    const auto& draws = group.pending_private_draws;
    const auto last = std::find_if(draws.rbegin(), draws.rend(), [&](const auto& entry) {
        return !issuer_only || entry.context_id == context.id;
    });
    if (last == draws.rend())
        return false;
    wait_for_program(thread, context, [this, &group, ticket = last->result->completion()] {
        if (!ticket->ready())
            return false;
        reap_private(group);
        return true;
    });
    host_call_->blocked_on = last->result->completion();
    return true;
}

void Arm64HostGles::settle_pending_private_sync(Sharegroup& group)
{
    while (!group.pending_private_draws.empty()) {
        wait_for_lazy_ticket(*group.pending_private_draws.front().result);
        reap_private(group);
    }
}

bool Arm64HostGles::defer_clear(Context& context, std::uint32_t thread,
    Arm64DisplayResources& display, const std::shared_ptr<Storage>& target, HostRectangle area,
    const GlesAttachmentClear& planes)
{
    reap_completed_pipelined_work();
    auto& group = sharegroups_.at(context.sharegroup);
    if (!group.worker || !group.worker->supports_deferred_cpu_draws())
        return false;
    const auto& shared = *target->iosurface;
    auto* gate = SurfaceStore::shared_page_publication_gate(shared);
    auto* tracker = SurfaceStore::shared_page_tracker(shared);
    if (!gate || !tracker || !tracker->usable() || target->width != shared.mapping.metadata.width ||
        target->height != shared.mapping.metadata.height)
        return false;
    auto seed = display.deferred_surface_seed(shared);
    const auto generation = tracker->generation();
    if (!seed || !generation)
        return false;
    const bool full = area == HostRectangle { 0, 0, target->width, target->height };
    auto& stream = lazy_shared_stream();
    std::shared_ptr<LazySharedBatch> batch;
    {
        std::unique_lock lock(stream.mutex);
        batch = stream.current(group.worker.get());
        if (batch && batch->published.load()) {
            stream.active.erase(group.worker.get());
            batch.reset();
        }
        // The worker owns a single pending attachment. Clearing an unrelated
        // FBO must not publish that attachment (it may be the next sampler).
        if (batch && (batch->superseded || batch->storage != target || batch->context != &context))
            return false;
    }
    const bool overwrite = full && std::ranges::all_of(context.color_mask, [](bool bit) { return bit; });
    std::shared_ptr<const DisplayFrame> baseline;
    if (batch && !overwrite && batch->shader_bootstrap &&
        !batch->confirmed.load(std::memory_order_acquire)) {
        // Resolve rejection before executing even the depth/stencil planes.
        if (!batch->settle_ready()) {
            wait_for_program(thread, context, [batch] { return batch->settle_ready(); });
            host_call_->blocked_on = batch->pending_tail();
            host_call_->retry_instruction = true;
            return true;
        }
        if (!batch->confirmed.load(std::memory_order_acquire) || !batch->healthy()) {
            // Obtain the preserved or retried image before touching any plane.
            if (!publish_image(target)) {
                record_gpu_failure(context);
                return true;
            }
            return false;
        }
    }
    if (!batch && !overwrite) {
        if (context.server_wait && wait_before_cpu_access(context, thread))
            return true;
        // Masked or partial clears must import the untouched pixels. A
        // generation-checked retained image avoids a second CPU snapshot.
        if (target->resident_surface_generation == generation)
            baseline = target->resident_cpu_frame.lock();
        if (!baseline)
            baseline = SurfaceStore::find_published_argb_frame(shared, *generation);
        if (!baseline || baseline->width != target->width || baseline->height != target->height ||
            baseline->pixels.size() != std::size_t { target->width } * target->height)
            return false;
    }

    GlesProgramDraw draw;
    draw.clear_argb = context.color;
    if (planes.depth || planes.stencil)
        draw.clear_attachments = std::make_shared<GlesAttachmentClear>(planes);
    GlesRasterState raster;
    raster.color_mask = context.color_mask;
    raster.render_target_inverted_vertical = target->inverted_vertical;
    raster.scissor_enabled = !full;
    // clip_scissor returned host rows. EGL and its deferred ROI use GL rows.
    if (!target->inverted_vertical)
        area.y = static_cast<std::int32_t>(target->height - area.height) - area.y;
    raster.scissor_box = { area.x, area.y, static_cast<std::int32_t>(area.width),
        static_cast<std::int32_t>(area.height) };
    const auto previous = batch ? batch->last_sequence.load() : 0;
    if (!baseline)
        baseline = std::make_shared<DisplayFrame>(DisplayFrame { target->width, target->height, 0, {} });
    std::size_t bytes {};
    std::shared_ptr<GlesProgramWorker::PreparedDraw> prepared;
    try {
        prepared = group.worker->prepare_cpu_draw(baseline, target->key, draw, 0, raster,
            thread, display.surface_store(), previous, &bytes);
    } catch (const std::length_error&) {
        // A legal maximum-size retained image alone fills the packet budget.
        // No reservation or submission has happened, so CPU fallback is safe.
        return false;
    }
    std::shared_ptr<LazyDrawReceipt> receipt;
    if (!prepared || !stream.submit(group, context, target, draw, raster, baseline, batch,
            gate, tracker, generation, previous, seed, prepared, receipt, true)) {
        // No command or gate change was accepted. A full batch needs only
        // an execution credit, never a synchronous CPU publication.
        wait_for_program(thread, context, [batch, bytes] {
            return (!batch || batch->settle_ready()) &&
                active_deferred.load(std::memory_order_relaxed) < deferred_limit &&
                gles_draw_preparation_capacity(bytes) && gles_host_work_capacity(0, bytes);
        });
        host_call_->retry_instruction = true;
        return true;
    }
    if (!receipt)
        return false;

    // A clear starts a chain with no shader preflight. Each successor
    // supplies this exact sequence; rejection cannot consume stale pixels.
    batch->depth_generation = 0;
    pipeline_tail_ = receipt->ticket->completion->completion();
    target->resident_cpu_frame.reset();
    target->resident_surface_generation.reset();
    target->resident_page_generations.clear();
    target->resident_draw_sequence = receipt->ticket->completion->sequence();
    return true;
}

void Arm64HostGles::draw_program(AddressSpace64& memory, Arm64State& cpu,
    Context& context, std::uint32_t thread, Arm64DisplayResources& display,
    const std::shared_ptr<Storage>& target, bool indexed)
{
    reap_completed_pipelined_work();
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

    std::shared_ptr<LazySharedBatch> pending_source;
    const auto wait_for_source = [&](const std::shared_ptr<LazySharedBatch>& producer) {
        if (arm64_perf_detail)
            ++arm64_perf_detail->draw_producer_waits;
        wait_for_program(thread, context, [producer] { return producer->settle_ready(); });
        host_call_->blocked_on = producer->pending_tail();
        host_call_->retry_instruction = true;
    };
    bool feedback = false;
    bool synchronous_feedback = false;
    bool samples_own_batch = false;
    bool has_texture_upload = false;
    GlesProgramDraw draw;
    thread_local DrawScratch scratch;
    const RecycleDraw recycle(draw, scratch);
    draw.program = context.program;
    draw.cache_uniforms = true;
    draw.dither_enabled = context.dither_enabled;
    draw.vertex_count = count;
    draw.state = program;
    // Only the packed output crosses the FIFO. The decoding buffers never
    // escape this serial staging pass.
    std::span<const std::uint16_t> source_vertices;
    if (indexed) {
        const auto index_size = index_type == unsigned_short ? 2U : 1U;
        thread_local std::vector<std::uint8_t> elements;
        elements.resize(std::size_t { count } * index_size);
        if (!cpu.x[4] || !memory.copy_out(cpu.x[4], std::as_writable_bytes(std::span { elements })))
            return set_error(context, invalid_operation);
        thread_local Arm64VertexPacking packing;
        source_vertices = packing.decode(elements, index_size == 2, draw.indices);
    }
    const auto& layout = group.draw_layout(context.program, *program);
    for (const auto& uniform : layout.samplers) {
        if (uniform.type == sampler_cube)
            return set_error(context, invalid_operation);
        const auto* assigned = program->uniform_at(uniform.location);
        const auto unit = assigned ? assigned->integer.value_or(0) : 0;
        if (uniform.size != 1 || unit < 0 ||
            static_cast<std::size_t>(unit) >= draw.samplers.size())
            return set_error(context, invalid_operation);
        const auto index = static_cast<std::size_t>(unit);
        if (draw.textures[index] || std::ranges::find(draw.feedback_samples, index,
                &GlesProgramDraw::FeedbackSample::unit) != draw.feedback_samples.end() ||
            std::ranges::find(draw.deferred_samples, index,
                &GlesProgramDraw::DeferredSample::unit) != draw.deferred_samples.end() ||
            std::ranges::find(draw.resident_samples, index,
                &GlesProgramDraw::ResidentSample::unit) != draw.resident_samples.end())
            continue;
        const auto& texture = context.texture_units[index][0];
        if (!texture || !texture->storage || !texture->storage->has_color())
            return set_error(context, invalid_operation);
        const auto& image = *texture->storage;
        auto* source_gate = image.iosurface
            ? SurfaceStore::shared_page_publication_gate(*image.iosurface) : nullptr;
        auto* destination_gate = target->iosurface
            ? SurfaceStore::shared_page_publication_gate(*target->iosurface) : nullptr;
        const bool self = texture->storage == target || (source_gate && source_gate == destination_gate);
        feedback |= self;
        const auto min_filter = texture->sampler.min_filter;
        const bool mipmapped = min_filter != nearest && min_filter != linear;
        const bool snapshot = self && !mipmapped && texture->sampler.max_anisotropy == 1.0F &&
            image.width == target->width && image.height == target->height &&
            image.inverted_vertical == target->inverted_vertical &&
            group.worker->supports_feedback_samples(layout.samplers.size() > 1) &&
            (image.iosurface
                ? target->iosurface && image.iosurface->mapping.metadata.width == image.width &&
                    image.iosurface->mapping.metadata.height == image.height &&
                    SurfaceStore::same_argb_backing(*image.iosurface, *target->iosurface)
                : image.target && image.target->work_succeeded());
        synchronous_feedback |= self && !snapshot;
        const auto snapshot_target = [&](std::shared_ptr<const GlesWorkCompletion> producer = {}) {
            draw.feedback_samples.push_back({ index, texture->sampler, image.width, image.height,
                image.inverted_vertical, std::move(producer) });
        };
        // Select the last writer, including clears and CPU fallback draws.
        // Private storage belongs to this sharegroup's single worker. Keep
        // other issuers and CPU mip uploads on the retry barrier.
        if (!group.pending_private_draws.empty()) {
            const auto& writers = group.pending_private_draws;
            const auto writer = std::find_if(writers.rbegin(), writers.rend(),
                [&](const auto& entry) { return entry.target == texture->storage; });
            if (writer != writers.rend()) {
                if (snapshot && writer->worker == group.worker && writer->context_id == context.id) {
                    snapshot_target(writer->result->completion());
                    continue;
                }
                if (writer->worker == group.worker && writer->context_id == context.id &&
                    texture->storage != target && !image.iosurface && !mipmapped &&
                    image.target && image.target->work_succeeded() &&
                    renderer_->program_target_api() == GlesProgramTarget::Api::ExternalMemoryFd &&
                    group.worker->shares_target_with(*renderer_)) {
                    draw.resident_samples.push_back({ index, renderer_, image.target,
                        texture->sampler, image.inverted_vertical, 0, texture->storage,
                        writer->result->completion() });
                    continue;
                }
                if (settle_pending_private_draw(group, context, thread)) {
                    if (arm64_perf_detail)
                        ++arm64_perf_detail->draw_producer_waits;
                    host_call_->retry_instruction = true;
                    return;
                }
            }
        }
        // A producer may have finished before dispatch or during the
        // barrier above. GetError consumes its error, not its dependency.
        if (image.private_writer && !image.private_writer->succeeded())
            return record_gpu_failure(context);
        if (snapshot) {
            snapshot_target();
            continue;
        }
        // Validate against the live base image, never a previous incarnation.
        // An unbound sampler produces opaque black for incomplete mip chains.
        if (mipmapped && !mipmap_complete(group.sampled_textures.texture(texture->name),
                image.width, image.height, image.iosurface ? rgba : image.internal_format))
            continue;
        if (image.iosurface && !mipmapped) {
            const auto& shared = *image.iosurface;
            if (source_gate && source_gate != destination_gate &&
                (!target->iosurface || destination_gate)) {
                auto& stream = lazy_shared_stream();
                std::unique_lock lock(stream.mutex);
                for (const auto& [worker, batch] : stream.active) {
                    if (!batch || batch->superseded || batch->published.load() || batch->gate != source_gate || batch->inverted != image.inverted_vertical ||
                        batch->storage->width != image.width || batch->storage->height != image.height ||
                        shared.mapping.metadata.width != image.width || shared.mapping.metadata.height != image.height ||
                        !SurfaceStore::same_argb_backing(shared, *batch->storage->iosurface))
                        continue;
                    if (!batch->settle_ready()) {
                        // A single same-context private consumer can take
                        // its lease on the FIFO. Reserve the source gate only
                        // after guest vertex reads and packet preparation.
                        if (worker == group.worker.get() && batch->context == &context &&
                            !target->iosurface && layout.samplers.size() == 1 &&
                            texture->sampler.max_anisotropy == 1.0F &&
                            group.worker->shares_target_with(*renderer_) &&
                            batch->confirmed.load(std::memory_order_acquire) && batch->healthy()) {
                            if (auto tail = batch->pending_tail()) {
                                pending_source = batch;
                                draw.deferred_samples.push_back({ index, texture->sampler, {}, {},
                                    GlesProgramDraw::DeferredSample::Pending { batch->storage->key,
                                        std::move(tail), image.width, image.height, image.inverted_vertical } });
                                break;
                            }
                        }
                        auto producer = batch;
                        lock.unlock();
                        wait_for_source(producer);
                        return;
                    }
                    if (!batch->healthy() || !batch->confirmed.load(std::memory_order_acquire))
                        break;
                    const auto key = batch->storage->key;
                    const auto valid = [&] {
                        return source_gate->pending_for({ key.owner, key.surface,
                                   reinterpret_cast<std::uintptr_t>(batch->context) }) &&
                            batch->cpu_generation && batch->cpu_generation ==
                                SurfaceStore::shared_page_tracker(shared)->generation();
                    };
                    if (valid() && group.worker->sample_deferred(draw, index, texture->sampler,
                            *worker, key, batch->last_sequence.load(), image.width, image.height,
                            image.inverted_vertical)) {
                        if (valid()) {
                            batch->last_used = ++stream.sequence;
                            samples_own_batch |= worker == group.worker.get();
                        } else
                            draw.deferred_samples.pop_back();
                    }
                    break;
                }
                if (!draw.deferred_samples.empty() && draw.deferred_samples.back().unit == index)
                    continue;
            }
        }
        if (!image.iosurface && (!mipmapped || (image.width == 1 && image.height == 1)) &&
            renderer_->program_target_api() == GlesProgramTarget::Api::ExternalMemoryFd &&
            group.worker->shares_target_with(*renderer_) && image.target->work_succeeded()) {
            const auto versions = image.target->generations();
            if (versions.gpu_newer()) {
                draw.resident_samples.push_back({ index, renderer_, image.target,
                    texture->sampler, image.inverted_vertical, versions.gpu, texture->storage });
                continue;
            }
        }
        // Complete mip chains still use the multi-level upload path.
        if (context.server_wait && wait_before_cpu_access(context, thread))
            return;
        if (!refresh_sampled_texture(group, *texture))
            return record_gpu_failure(context);
        draw.textures[index] = texture->name;
        has_texture_upload = true;
    }
    const auto vertex_count = indexed ? static_cast<std::uint32_t>(source_vertices.size()) : count;
    std::uint64_t remaining = 64U * 1024U * 1024U;
    draw.attributes.reserve(std::min(layout.attributes.size(), context.vertices.size()));
    for (const auto location : layout.attributes) {
        if (location >= context.vertices.size())
            return set_error(context, invalid_operation);
        const auto& vertex = context.vertices[location];
        // A disabled array is the default constant, even if this slot held
        // a normalized client array in the previous program.
        auto& attribute = draw.attributes.emplace_back();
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
            attribute.client.swap(scratch.clients[location]);
            attribute.client.resize(static_cast<std::size_t>(size));
            if (!copy_arm64_vertices(memory, vertex.address, vertex.stride, first,
                    source_vertices, stride, attribute.client))
                return set_error(context, invalid_operation);
        }
    }
    // A private GL attachment has no guest-visible page backing. Keep its
    // authoritative contents on the renderer until a CPU consumer requests it.
    // Private CPU-only renderers can use the same single FIFO transaction
    // as a failed native capture, including pre-draw attachment snapshots.
    const bool private_fifo = !target->iosurface && !synchronous_feedback && draw.color_outputs.empty();
    const bool native_target = private_fifo || (!target->iosurface &&
        group.worker->shares_target_with(*renderer_));
    if (!target->iosurface && !native_target && group.writing(target.get()) &&
        settle_pending_private_draw(group, context, thread)) {
        host_call_->retry_instruction = true;
        return;
    }
    DisplayFrame frame { target->width, target->height, 0, { } };
    std::shared_ptr<const DisplayFrame> retained_frame;
    GuestSurfaceWriteTracker* tracker = nullptr;
    std::optional<std::uint64_t> surface_generation;
    std::vector<std::uint64_t> surface_generations;
    std::uint64_t previous_sequence { };
    const auto generations_match = [](const auto& pages,
                                       std::span<const std::uint64_t> expected) {
        return !expected.empty() && std::ranges::equal(pages, expected,
            std::ranges::equal_to {}, [](const auto& page) {
                const auto lock = page->lock_instruction_read();
                return page->shared_write_generation();
            });
    };
    const auto capture_baseline = [target, generations_match, native_target, renderer = renderer_](
                                      auto& baseline_frame, auto& baseline_retained_frame, auto& baseline_tracker,
                                      auto& baseline_surface_generation, auto& baseline_surface_generations,
                                      auto& baseline_previous_sequence) {
        baseline_frame = DisplayFrame { target->width, target->height, 0, {} };
        baseline_retained_frame.reset();
        baseline_surface_generation.reset();
        baseline_surface_generations.clear();
        baseline_previous_sequence = 0;
        if (target->iosurface) {
            baseline_tracker = SurfaceStore::shared_page_tracker(*target->iosurface);
            if (baseline_tracker && !baseline_tracker->usable())
                baseline_tracker = nullptr;
            if (baseline_tracker)
                baseline_surface_generation = baseline_tracker->generation();
            const auto& pages = target->iosurface->pages;
            const auto& resident_generations = target->resident_page_generations;
            baseline_retained_frame = target->resident_cpu_frame.lock();
            const auto retained_pixels_current = [&] {
                return baseline_tracker
                    ? baseline_surface_generation && baseline_surface_generation == target->resident_surface_generation &&
                        baseline_tracker->generation() == baseline_surface_generation
                    : generations_match(pages, resident_generations);
            };
            if (baseline_retained_frame && retained_pixels_current()) {
                if (!baseline_tracker)
                    baseline_surface_generations = resident_generations;
                baseline_previous_sequence = target->resident_draw_sequence;
            } else {
                baseline_retained_frame.reset();
                // Capture generations before reading input pixels so a racing
                // write still forces the completion merge.
                if (!baseline_tracker) {
                    baseline_surface_generations.reserve(pages.size());
                    for (const auto& page : pages) {
                        if (!page || !page->shared_write_tracking_enabled() || page->file_backed()) {
                            baseline_surface_generations.clear();
                            break;
                        }
                        baseline_surface_generations.push_back(page->shared_write_generation());
                    }
                }
                if (baseline_surface_generation)
                    baseline_retained_frame = SurfaceStore::find_published_argb_frame(
                        *target->iosurface, *baseline_surface_generation);
                if (!baseline_retained_frame) {
                    const Arm64Timer read { Arm64Phase::Readback, true };
                    auto pixels = SurfaceStore::read_shared_argb(*target->iosurface);
                    if (!pixels)
                        return false;
                    baseline_frame = DisplayFrame { target->width, target->height, 0U, std::move(*pixels) };
                }
                if ((baseline_tracker || baseline_surface_generations == resident_generations) && retained_pixels_current())
                    baseline_previous_sequence = target->resident_draw_sequence;
            }
        } else if (!native_target) {
            const Arm64Timer read { Arm64Phase::Readback, true };
            if (!renderer->read_surface(*target->target, baseline_frame))
                return false;
        }
        return true;
    };
    std::shared_ptr<const DisplayFrame> lazy_baseline;
    std::shared_ptr<LazySharedBatch> lazy_batch;
    std::uint64_t lazy_previous {};
    std::shared_ptr<SurfaceCpuAccessSet> ordinary_access;
    const auto pin_ordinary_target = [target](auto& access) {
        if (!target->iosurface || access)
            return true;
        auto pages = std::make_shared<SurfaceCpuAccessSet>();
        if (!SurfaceStore::pin_shared_argb_access(*target->iosurface, *pages))
            return false;
        access = std::move(pages);
        return true;
    };
    auto* gate = target->iosurface
        ? SurfaceStore::shared_page_publication_gate(*target->iosurface)
        : nullptr;
    using DeferredStatus = GlesDeferredDrawStatus;
    using Receipt = LazyDrawReceipt;
    // A worker has one deferred slot. Keep its sampled source pending and
    // publish the independent destination via the ordinary output path.
    auto seed = gate && !samples_own_batch && group.worker->supports_deferred_cpu_draws()
        ? display.deferred_surface_seed(*target->iosurface)
        : nullptr;
    // The CPU baseline is needed only at the beginning of a batch. Acquiring a
    // pixel snapshot on each draw would itself observe the previous draw.
    if (seed) {
        auto& shared_draw = lazy_shared_stream();
        std::shared_ptr<LazySharedBatch> current;
        {
            const std::lock_guard lock(shared_draw.mutex);
            current = shared_draw.current(group.worker.get());
            if (current && (current->superseded || current->storage != target ||
                               current->worker_owner != group.worker ||
                               current->context != &context)) {
                current.reset();
            }
        }
        // Retire a settled rejection before capturing a fresh first image.
        // No dependent draw should inherit a rejected sequence as a version.
        if (current && !current->published.load(std::memory_order_acquire) &&
            (current->healthy() || !current->settle_ready())) {
            // Once confirmed (or clear-started), subsequent draws reuse the
            // resident EGL target and need only dimensions so they do not
            // recharge the full baseline pixels against the 64 MiB cap.
            lazy_baseline = current->confirmed.load(std::memory_order_acquire) || !current->shader_bootstrap
                ? current->empty_baseline
                : current->baseline;
            lazy_previous = current->last_sequence;
            lazy_batch = std::move(current);
        }
    }
    if (!lazy_batch) {
        if (!native_target && context.server_wait && wait_before_cpu_access(context, thread))
            return;
        if ((target->iosurface && !samples_own_batch &&
                !drain_lazy_shared(target.get(), nullptr, false, group.worker.get())) ||
            (!seed && !pin_ordinary_target(ordinary_access)))
            return record_gpu_failure(context);
        if (seed) {
            const auto& shared = *target->iosurface;
            tracker = SurfaceStore::shared_page_tracker(shared);
            if (tracker && SurfaceStore::shared_page_publication_gate(shared) == gate) {
                surface_generation = tracker->generation();
                lazy_previous = lazy_shared_resident::published_sequence(
                    { target, group.worker, &context, gate, tracker->publication(),
                        target->inverted_vertical }, surface_generation);
                if (lazy_previous) {
                    // Reuse the zero-copy cached published frame when available
                    // so the first shader draw of a frame can pipeline without a
                    // confirmation wait while EGL still skips upload if resident.
                    lazy_baseline = SurfaceStore::find_published_argb_frame(shared, *surface_generation);
                    if (!lazy_baseline || lazy_baseline->width != target->width ||
                        lazy_baseline->height != target->height) {
                        lazy_baseline = std::make_shared<DisplayFrame>(
                            DisplayFrame { target->width, target->height, 0U, {} });
                    }
                }
            }
        }
        if (!lazy_baseline) {
            if (!capture_baseline(frame, retained_frame, tracker, surface_generation,
                        surface_generations, previous_sequence))
                return record_gpu_failure(context);
            if (seed && tracker && surface_generation) {
                lazy_baseline = retained_frame;
                if (!lazy_baseline) {
                    lazy_baseline = std::make_shared<DisplayFrame>(std::move(frame));
                    retained_frame = lazy_baseline;
                }
                lazy_previous = previous_sequence;
            }
        }
    }
    GlesRasterState raster;
    raster.resources = has_texture_upload ? &group.sampled_textures : nullptr;
    raster.viewport_x = context.viewport[0];
    raster.viewport_y = context.viewport[1];
    raster.viewport_width = static_cast<std::uint32_t>(context.viewport[2]);
    raster.viewport_height = static_cast<std::uint32_t>(context.viewport[3]);
    raster.scissor_enabled = context.scissor;
    raster.scissor_box = context.scissor_rectangle;
    raster.blend_enabled = context.blend_enabled;
    raster.blend_source = context.blend_source;
    raster.blend_destination = context.blend_destination;
    raster.blend_color = context.blend_constant;
    raster.color_mask = context.color_mask;
    raster.render_target_inverted_vertical = target->inverted_vertical;
    // The packet retains each sampled Storage through execution. The last
    // reader on this single FIFO covers all earlier readers as well.
    const auto track_samples = [&context](const GlesProgramDraw& packet,
                                   const std::shared_ptr<const GlesWorkCompletion>& completion) {
        for (const auto& sample : packet.resident_samples)
            context.texture_units[sample.unit][0]->storage->last_sample = completion;
    };
    std::shared_ptr<GlesProgramWorker::PreparedDraw> initial_prepared;
    // A full CPU image can bootstrap a compatible attachment. A version-only
    // hint may have been evicted and must retain its synchronous rejection retry.
    const bool compatible_input = lazy_batch
        ? lazy_previous && (lazy_batch->confirmed.load(std::memory_order_acquire) ||
              !lazy_batch->shader_bootstrap || !lazy_baseline->pixels.empty()) &&
            lazy_batch->healthy() && lazy_batch->inverted == target->inverted_vertical &&
            draw.depth_generation == lazy_batch->depth_generation
        : lazy_baseline && !lazy_baseline->pixels.empty();
    const bool pipeline_deferred = !synchronous_feedback && compatible_input && lazy_baseline &&
        lazy_baseline->width == target->width && lazy_baseline->height == target->height &&
        (lazy_baseline->pixels.empty() ||
            lazy_baseline->pixels.size() == std::size_t { target->width } * target->height) &&
        program->deferred_cpu_compatible &&
        !draw.depth_test && !draw.stencil_attachment && !draw.primary_slot &&
        draw.color_outputs.empty() && draw.indices_u32.empty() &&
        draw.instance_count == 1 &&
        target->width && target->height &&
        target->width <= static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max()) &&
        target->height <= static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max()) &&
        (!raster.scissor_enabled || (raster.scissor_box[2] >= 0 && raster.scissor_box[3] >= 0));
    bool admission_blocked = false;
    if (pipeline_deferred) {
        auto prepared = group.worker->prepare_cpu_draw(lazy_baseline, target->key, draw, mode,
            raster, thread, display.surface_store(), lazy_previous);
        admission_blocked = !prepared;
        if (prepared && group.worker->inputs_ready(prepared)) {
            std::shared_ptr<Receipt> receipt;
            admission_blocked = !lazy_shared_stream().submit(group, context, target, draw, raster,
                lazy_baseline, lazy_batch, gate, tracker, surface_generation,
                lazy_previous, seed, prepared, receipt, true);
            if (receipt) {
                const auto completion = receipt->ticket->completion->completion();
                track_samples(draw, completion);
                pipeline_tail_ = completion;
                if (arm64_perf_detail)
                    ++arm64_perf_detail->draw_deferred;
                return;
            }
        }
        initial_prepared = std::move(prepared);
    }
    // Native capture and its CPU fallback are one FIFO operation. Even the
    // first draw after a clear needs no round trip to confirm the target.
    bool try_native = native_target;
    const bool pipeline_native = private_fifo &&
        std::ranges::none_of(draw.resident_samples,
            [&](const auto& sample) { return sample.surface == target->target; });
    if (pipeline_native) {
        std::size_t bytes {};
        try {
            initial_prepared = group.worker->prepare_draw(frame, target->key, draw, mode,
                raster, thread, bytes, true, true, display.surface_store(),
                GlesProgramWorker::TargetCapture::PrivateFifo);
        } catch (const std::length_error&) {
            try_native = false;
        }
        admission_blocked = try_native && (!initial_prepared ||
            GlesProgramWorker::can_capture_private_target(*initial_prepared));
        std::optional<SurfacePublicationGate::Draw> source_reservation;
        if (pending_source && initial_prepared && admission_blocked) {
            // Temporarily exclude drain/swap until FIFO admission. Dropping
            // the inherited reservation restores the original CPU drain.
            const auto& source = *pending_source;
            const auto key = source.storage->key;
            source_reservation.emplace(source.gate->try_begin_draw(
                { key.owner, key.surface, reinterpret_cast<std::uintptr_t>(source.context) },
                [] { return false; }));
            const auto* source_tracker = SurfaceStore::shared_page_tracker(*source.storage->iosurface);
            if (!*source_reservation || source.published.load() || !source_tracker || !source_tracker->usable() ||
                !source.cpu_generation || source.cpu_generation != source_tracker->generation() ||
                source.last_sequence.load() != draw.deferred_samples.front().pending->completion->sequence())
                admission_blocked = false;
        }
        if (initial_prepared && admission_blocked &&
            pipeline_private(group, context, target, [&] {
                return group.worker->enqueue_private_draw(initial_prepared, renderer_, target->target, target, true);
            })) {
            track_samples(draw, group.pending_private_draws.back().result->completion());
            if (arm64_perf_detail)
                ++arm64_perf_detail->draw_private;
            return;
        }
    }
    if (pending_source) {
        // A retry must revalidate ownership and lease the settled image.
        wait_for_source(pending_source);
        return;
    }
    if (arm64_perf_detail) {
        if (admission_blocked)
            ++arm64_perf_detail->draw_admission_waits;
        else if (lazy_baseline && !feedback)
            ++arm64_perf_detail->draw_confirmation_waits;
        else {
            using Reason = Arm64PerfDetail::OrdinaryWait;
            const auto reason = feedback ? Reason::Feedback :
                !target->iosurface ? Reason::PrivateCapture :
                samples_own_batch ? Reason::OwnBatch :
                !gate || !tracker || !surface_generation ? Reason::Untracked : Reason::NoSeed;
            arm64_perf_detail->ordinary_wait(reason);
        }
    }
    wait_for_program(thread, context, [this, &group, &context, &display, target, thread, mode,
        pipeline_native, pipeline_deferred, track_samples,
        draw = std::move(draw), frame = std::move(frame), raster, previous_sequence,
        retained_frame = std::move(retained_frame), renderer = renderer_, native_target = try_native,
        generations_match, tracker, surface_generation, capture_baseline,
        surface_generations = std::move(surface_generations),
        lazy_baseline = std::move(lazy_baseline), lazy_batch = std::move(lazy_batch),
        lazy_previous, gate, seed = std::move(seed), receipt = std::shared_ptr<Receipt> {},
        pin_ordinary_target, ordinary_access = std::move(ordinary_access),
        prepared = std::move(initial_prepared),
        capture = std::shared_ptr<GlesWorkResult> { },
        gpu = std::shared_ptr<GlesWorkResult> { }]
        () mutable {
            // Another task may have reserved this destination while admission
            // was parked. Do not fall back to an ordinary CPU write through
            // its swap, even if a CPU observer already drained the gate.
            if (target->iosurface && !receipt && !ordinary_access && swap_blocks_write(*target->iosurface))
                return false;
            // This slow path can still fall back to a CPU read after
            // preparation. No CPU capture may overtake a server wait.
            if (context.server_wait) {
                if (!context.server_wait->ready()) {
                    host_call_->blocked_on = context.server_wait;
                    return false;
                }
                context.server_wait.reset();
            }
            // Sampled inputs were fenced before preparation. A native or
            // deferred capture is itself ordered after all private writers.
            if (lazy_baseline && !receipt) {
                if (!prepared) {
                    prepared = group.worker->prepare_cpu_draw(lazy_baseline,
                        target->key, draw, mode, raster, thread, display.surface_store(),
                        lazy_previous);
                    if (!prepared)
                        return false;
                }
                if (group.worker->inputs_ready(prepared)) {
                    if (!lazy_shared_stream().submit(group, context, target, draw, raster,
                            lazy_baseline, lazy_batch, gate, tracker, surface_generation,
                            lazy_previous, seed, prepared, receipt, pipeline_deferred))
                        return false;
                    if (pipeline_deferred && receipt) {
                        const auto completion = receipt->ticket->completion->completion();
                        track_samples(draw, completion);
                        pipeline_tail_ = completion;
                        if (arm64_perf_detail)
                            ++arm64_perf_detail->draw_deferred;
                        return true;
                    }
                }
            }
            if (receipt) {
                if (!continuation_ready(receipt->ticket->completion))
                    return false;
                lazy_batch->settle_ready();
                const auto status = receipt->settle();
                if (status == DeferredStatus::Drawn || status == DeferredStatus::CpuDrawn) {
                    lazy_batch->depth_generation = draw.depth_generation;
                    return true;
                }
                if (status == DeferredStatus::Failed) {
                    static_cast<void>(publish_context(context));
                    record_gpu_failure(context);
                    return true;
                }
                // Rejection occurs before GL mutation.
            }
            if (target->iosurface && !ordinary_access) {
                if (!drain_lazy_shared(target.get(), nullptr, false, group.worker.get()) ||
                    !pin_ordinary_target(ordinary_access)) {
                    record_gpu_failure(context);
                    return true;
                }
                // A rejected first draw may still have its exact CPU input.
                // Inherited batches and version-only hints have no retained frame.
                const bool current_input = retained_frame && tracker && surface_generation &&
                    tracker->generation() == surface_generation;
                if (!current_input && !capture_baseline(frame, retained_frame, tracker,
                        surface_generation, surface_generations, previous_sequence)) {
                    record_gpu_failure(context);
                    return true;
                }
                receipt.reset();
                prepared.reset();
                lazy_baseline.reset();
            }
            if (native_target && !prepared) {
                std::size_t bytes {};
                try {
                    prepared = group.worker->prepare_draw(frame, target->key, draw, mode,
                        raster, thread, bytes, true, true, display.surface_store(),
                        pipeline_native ? GlesProgramWorker::TargetCapture::PrivateFifo
                                        : GlesProgramWorker::TargetCapture::Retained);
                    if (!prepared)
                        return false;
                } catch (const std::length_error&) {
                    // External target preparation can require more credit than
                    // an ordinary owned CPU draw at this attachment size.
                    native_target = false;
                }
            }
            if (native_target && GlesProgramWorker::can_capture_private_target(*prepared)) {
                // A credit miss on a pipeline-eligible draw only waits for
                // admission. Use exactly the same fallback and sample fence
                // as immediate admission, without replaying guest memory.
                if (pipeline_native) {
                    if (!pipeline_private(group, context, target, [&] {
                            return group.worker->enqueue_private_draw(
                                prepared, renderer, target->target, target, true);
                        }))
                        return false;
                    track_samples(draw, group.pending_private_draws.back().result->completion());
                    if (arm64_perf_detail)
                        ++arm64_perf_detail->draw_private;
                    return true;
                }
                if (!gpu)
                    gpu = group.worker->enqueue_private_draw(prepared, renderer, target->target, target);
                if (!continuation_ready(gpu))
                    return false;
                if (!gpu->succeeded()) {
                    target->private_writer = gpu->completion();
                    record_gpu_failure(context);
                    return true;
                }
                if (gpu->frame.host_surface) {
                    target->private_writer = gpu->completion();
                    return true;
                }
                gpu.reset();
                prepared.reset();
                native_target = false;
            }
            if (native_target && !group.worker->inputs_ready(prepared)) {
                if (!capture)
                    capture = group.worker->enqueue_input_readback(
                        prepared, renderer, target->target, true);
                if (!continuation_ready(capture))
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
                if (!target->iosurface && frame.pixels.empty()) {
                    if (group.writing(target.get()))
                        return false;
                    const Arm64Timer read { Arm64Phase::Readback, true };
                    if (!renderer->read_surface(*target->target, frame)) {
                        record_gpu_failure(context);
                        return true;
                    }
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
                    record_gpu_failure(context);
                    return true;
                }
            }
            if (!gpu)
                gpu = group.worker->enqueue_draw(prepared, GlesProgramWorker::DrawOutput::CpuFrame);
            if (!continuation_ready(gpu))
                return false;
            if (!gpu->succeeded()) {
                if (!target->iosurface)
                    target->private_writer = gpu->completion();
                record_gpu_failure(context);
                return true;
            }
            if (native_target) {
                if (gpu->frame.host_surface != target->target || !gpu->frame.pixels.empty())
                    record_gpu_failure(context);
                else
                    target->private_writer = gpu->completion();
                return true;
            }
            const HostRectangle full { 0, 0, target->width, target->height };
            const Arm64Timer readback { Arm64Phase::Readback, true };
            const auto crop = GlesProgramWorker::cpu_draw_readback_region(*prepared);
            const auto area = crop.value_or(full);
            const auto pixel_count = std::size_t { target->width } * target->height;
            auto& result = gpu->frame;
            if (area.x < 0 || area.y < 0 ||
                std::uint64_t { static_cast<std::uint32_t>(area.x) } + area.width > target->width ||
                std::uint64_t { static_cast<std::uint32_t>(area.y) } + area.height > target->height ||
                result.width != area.width || result.height != area.height ||
                result.pixels.size() != std::size_t { area.width } * area.height) {
                record_gpu_failure(context);
                return true;
            }
            const auto surface_offset = [&](std::uint32_t row) {
                return (std::size_t { static_cast<std::uint32_t>(area.y) } + row) *
                    target->width + static_cast<std::uint32_t>(area.x);
            };
            std::optional<std::vector<std::uint32_t>> current;
            SurfaceCpuAccessSet surface_access;
            if (target->iosurface) {
                // The retained-frame writeback calls the guest publisher
                // while holding a HostSurface lock. Resolve every physical
                // owner first so it cannot wait on the render FIFO there.
                if (!ordinary_access &&
                    !SurfaceStore::pin_shared_argb_access(*target->iosurface, surface_access)) {
                    record_gpu_failure(context);
                    return true;
                }
                // Preserve channels written by another client while the draw
                // was in flight, relative to the input used by EGL.
                const bool unchanged = tracker
                    ? surface_generation && tracker->generation() == surface_generation
                    : generations_match(target->iosurface->pages, surface_generations);
                if (!unchanged) {
                    current = SurfaceStore::read_shared_argb(*target->iosurface);
                    if (!current || current->size() != pixel_count) {
                        record_gpu_failure(context);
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
            if (!target->ensure_publication_target()) {
                record_gpu_failure(context, out_of_memory);
                return true;
            }
            auto retained_baseline = target->iosurface && crop && area.width && area.height && !current
                ? GlesProgramWorker::take_retained_cpu_draw_baseline(*prepared) : nullptr;
            if (crop && !retained_baseline) {
                auto pixels = current ? std::move(*current)
                                      : GlesProgramWorker::take_cpu_draw_baseline(*prepared);
                for (std::uint32_t row = 0; row < area.height && area.width != 0; ++row) {
                    std::copy_n(result.pixels.data() + std::size_t { row } * area.width,
                        area.width, pixels.data() + surface_offset(row));
                }
                result.pixels = std::move(pixels);
            }
            // An empty draw still completes the existing publication and seed
            // update. Other cropped draws touch only their proven rectangle.
            const auto write_area = area.width && area.height ? area : full;
            std::optional<std::uint64_t> published_generation;
            if (retained_baseline) {
                const auto published = target->target->replace_cpu_retained_region(
                    area, result.pixels, std::move(retained_baseline), [&] {
                        return display.write_retained_surface_argb(*target->iosurface,
                            result.pixels, area, surface_generations, SurfaceStore::ArgbSource::Rectangle,
                            &published_generation);
                    });
                if (!published) {
                    record_gpu_failure(context);
                    return true;
                }
                target->resident_cpu_frame = published;
            } else {
                if (target->iosurface) {
                    if (current) {
                        surface_generation.reset();
                        surface_generations.clear();
                    }
                    if (!display.write_retained_surface_argb(*target->iosurface,
                            result.pixels, write_area, surface_generations, SurfaceStore::ArgbSource::FullSurface,
                            &published_generation)) {
                        record_gpu_failure(context);
                        return true;
                    }
                }
                // A failed publication must never pair an older image with the
                // generations and draw sequence of the newly written target.
                target->resident_cpu_frame.reset();
                if (!published_generation && !surface_generation && surface_generations.empty()) {
                    target->target->replace_cpu(std::move(result.pixels));
                } else {
                    target->resident_cpu_frame =
                        target->target->replace_cpu_retained(std::move(result.pixels));
                }
            }
            if (target->iosurface) {
                if (published_generation)
                    SurfaceStore::cache_published_argb_frame(*target->iosurface,
                        *published_generation, target->resident_cpu_frame.lock());
                // Advance by this draw's one owned publication only. An
                // interleaved alias write must invalidate the retained copy.
                if (surface_generation)
                    ++*surface_generation;
                target->resident_surface_generation = surface_generation;
                target->resident_page_generations = std::move(surface_generations);
                target->resident_draw_sequence = gpu->sequence();
            } else {
                target->private_writer.reset();
            }
            return true;
        });
}

} // namespace ilemu::runtime_detail
