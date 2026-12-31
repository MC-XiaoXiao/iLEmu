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
    // Both pipelines use ProgramExecutor's 256 ordinary command, result
    // and preparation slots. Let either borrow the whole draw budget, leaving
    // 32 slots for other work. The executor still enforces its byte limits,
    // and blocking deferred readback/discard have independent emergency credits.
    constexpr unsigned draw_limit = 224;
    std::atomic<unsigned> active_draws {}, active_private {}, active_deferred {};

    bool reserve_ticket(std::atomic<unsigned>& pipeline)
    {
        auto n = active_draws.load(std::memory_order_relaxed);
        while (n < draw_limit) {
            if (active_draws.compare_exchange_weak(n, n + 1, std::memory_order_relaxed)) {
                pipeline.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
        }
        return false;
    }

    // Wake either kind of waiter, including on a failed enqueue. Its owner
    // may already have polled this completion epoch in a different task.
    void release_tickets(std::atomic<unsigned>& pipeline, unsigned n = 1)
    {
        if (!n)
            return;
        pipeline.fetch_sub(n, std::memory_order_relaxed);
        if (active_draws.fetch_sub(n, std::memory_order_relaxed) == draw_limit)
            notify_gles_capacity_available();
    }

    bool draw_capacity(std::size_t bytes)
    {
        return active_draws.load(std::memory_order_relaxed) < draw_limit &&
            gles_draw_preparation_capacity(bytes) && gles_host_work_capacity(0, bytes);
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
    constexpr std::uint32_t float_vec4 = 0x8b52;
    constexpr std::uint32_t bool_vec2 = 0x8b57;
    constexpr std::uint32_t bool_vec4 = 0x8b59;
    constexpr std::uint32_t float_mat3 = 0x8b5b;
    constexpr std::uint32_t float_mat4 = 0x8b5c;
    constexpr std::uint32_t sampler_2d = 0x8b5e;
    constexpr std::uint32_t sampler_rect = 0x8b63;
    constexpr std::uint32_t sampler_cube = 0x8b60;

    // Staging never crosses the FIFO. Recycle small packed buffers after
    // snapshotting, but not their sampler references or large guest uploads.
    // A slow continuation takes the vectors by move and owns them instead.
    struct DrawScratch {
        std::vector<GlesProgramDraw::Attribute> attributes;
        std::vector<std::byte> spill;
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
            draw.spill.swap(scratch.spill);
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
            draw.spill.clear();
            if (draw.spill.capacity() <= 64 * 1024)
                draw.spill.swap(scratch.spill);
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
        if (uniform.type != sampler_2d && uniform.type != sampler_rect && uniform.type != sampler_cube)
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
    wait_for_program(thread, context, [&group, output = output_, renderer = renderer_,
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
                // Both device identities are fixed for the worker lifetime.
                group.shared_targets = group.worker->shares_target_with(*renderer);
                group.fd_targets = group.shared_targets &&
                    renderer->program_target_api() == GlesProgramTarget::Api::ExternalMemoryFd;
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
    std::uint32_t level, std::uint32_t width, std::uint32_t height,
    std::uint32_t format, std::uint32_t type) const
{
    using Upload = EaglContextFirstArm64Profile::QuartzCoreBitmap::Upload;
    if (!quartzcore_bitmap_ || pixels == 0 || pixels != cpu.x[28])
        return std::nullopt;
    const auto pixel_bytes = gles_client_pixel_bytes(format, type);
    if (!pixel_bytes)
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
        const auto row_width = std::uint64_t { std::max(1U, *base_width >> index) } * pixel_bytes;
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
    case Gl::VertexAttribPointer: {
        const auto type = u(3);
        const auto component_size = vertex_component_size(type);
        if (!component_size)
            return error(invalid_enum);
        if (u(1) >= context.vao().vertices.size() || u(2) < 1 || u(2) > 4 || i(5) < 0)
            return error(invalid_value);
        auto& vertex = context.vao().vertices[u(1)];
        vertex.buffer = context.array;
        vertex.address = cpu.x[6];
        vertex.size = u(2);
        vertex.type = type;
        vertex.normalized = static_cast<std::uint8_t>(u(4)) != 0;
        vertex.stride = u(5);
        return;
    }
    case Gl::EnableVertexAttribArray:
    case Gl::DisableVertexAttribArray:
        if (u(1) >= context.vao().vertices.size())
            return error(invalid_value);
        context.vao().vertices[u(1)].enabled = operation == Gl::EnableVertexAttribArray;
        return;
    case Gl::VertexAttrib1f:
    case Gl::VertexAttrib2f:
    case Gl::VertexAttrib3f:
    case Gl::VertexAttrib4f:
    case Gl::VertexAttrib1fv:
    case Gl::VertexAttrib2fv:
    case Gl::VertexAttrib3fv:
    case Gl::VertexAttrib4fv: {
        if (u(1) >= context.constants.size())
            return error(invalid_value);
        const bool pointer = operation >= Gl::VertexAttrib1fv;
        const auto count = static_cast<unsigned>(operation) -
            static_cast<unsigned>(pointer ? Gl::VertexAttrib1fv : Gl::VertexAttrib1f) + 1;
        std::array<float, 4> value { 0, 0, 0, 1 };
        if (pointer) {
            if (!memory.copy_out(cpu.x[2], std::as_writable_bytes(std::span { value }.first(count))))
                return error(invalid_operation);
        } else {
            for (unsigned j = 0; j < count; ++j)
                value[j] = std::bit_cast<float>(static_cast<std::uint32_t>(cpu.v[j][0]));
        }
        context.constants[u(1)] = value;
        return;
    }
    default:
        break;
    }

    // ProgramUniform inserts one integer argument. S0-S3 do not shift.
    const bool direct = operation >= Gl::ProgramUniform1iEXT && operation < Gl::Count;
    if (direct) {
        constexpr std::array ordinary { Gl::Uniform1i, Gl::Uniform1f, Gl::Uniform1iv,
            Gl::Uniform1fv, Gl::Uniform2fv, Gl::Uniform3fv, Gl::Uniform4fv,
            Gl::UniformMatrix2fv, Gl::UniformMatrix3fv, Gl::UniformMatrix4fv };
        static_assert(ordinary.size() == gl_count - static_cast<unsigned>(Gl::ProgramUniform1iEXT));
        operation = ordinary[static_cast<unsigned>(operation) - static_cast<unsigned>(Gl::ProgramUniform1iEXT)];
    }
    unsigned rows = 0, columns = 1;
    bool scalar = false, integral = false;
    switch (operation) {
    case Gl::Uniform1i: integral = scalar = true; rows = 1; break;
    case Gl::Uniform1f: scalar = true; rows = 1; break;
    case Gl::Uniform2f: scalar = true; rows = 2; break;
    case Gl::Uniform3f: scalar = true; rows = 3; break;
    case Gl::Uniform4f: scalar = true; rows = 4; break;
    case Gl::Uniform1fv: rows = 1; break;
    case Gl::Uniform2fv: rows = 2; break;
    case Gl::Uniform3fv: rows = 3; break;
    case Gl::Uniform4fv: rows = 4; break;
    case Gl::Uniform1iv: integral = true; rows = 1; break;
    case Gl::Uniform2iv: integral = true; rows = 2; break;
    case Gl::Uniform3iv: integral = true; rows = 3; break;
    case Gl::Uniform4iv: integral = true; rows = 4; break;
    case Gl::UniformMatrix2fv: rows = columns = 2; break;
    case Gl::UniformMatrix3fv: rows = columns = 3; break;
    case Gl::UniformMatrix4fv: rows = columns = 4; break;
    default: break;
    }
    if (rows) {
        const auto object = direct ? u(1) : context.program;
        const unsigned arg = direct ? 2 : 1;
        const auto location = i(arg);
        const auto requested = scalar ? 1 : i(arg + 1);
        if (requested < 0 || (columns > 1 && static_cast<std::uint8_t>(u(arg + 2))))
            return error(invalid_value);
        if (location == -1)
            return;
        auto* current = objects.program(object);
        const auto* ref = current && current->linked ? current->reflection(location) : nullptr;
        if (!ref || (!ref->array && requested > 1))
            return error(invalid_operation);
        const auto shape = *ref;
        const auto type = shape.type;
        const bool sampler = type == sampler_2d || type == sampler_cube || type == sampler_rect;
        const bool boolean = type >= bool_type && type <= bool_vec4;
        const auto expected = columns > 1 ? 0x8b5aU + rows - 2
            : integral ? (rows == 1 ? int_type : 0x8b53U + rows - 2)
                       : (rows == 1 ? float_type : float_vec2 + rows - 2);
        if (type != expected && !(integral && rows == 1 && sampler) &&
            !(boolean && columns == 1 && type == bool_type + rows - 1))
            return error(invalid_operation);
        const auto count = std::min(static_cast<unsigned>(requested), shape.size - shape.element);
        if (!count)
            return;
        const auto components = rows * columns;
        if (shape.size > GlesProgramState::maximum_uniform_components / components)
            return error(invalid_operation);
        const auto length = std::size_t(count) * components;
        const auto offset = std::size_t(shape.element) * components;
        std::array<float, 16> small {};
        std::span<float> words = small;
        if (length > small.size()) {
            group.uniform_scratch.resize(length);
            words = group.uniform_scratch;
        }
        words = words.first(length);
        if (scalar) {
            for (unsigned j = 0; j < rows; ++j)
                words[j] = std::bit_cast<float>(integral ? u(arg + 1) : static_cast<std::uint32_t>(cpu.v[j][0]));
        } else if (!memory.copy_out(cpu.x[arg + (columns > 1 ? 3 : 2)], std::as_writable_bytes(words))) {
            return error(invalid_operation);
        }
        if (sampler && std::ranges::any_of(words, [](float v) {
                return std::bit_cast<std::uint32_t>(v) >= programmable_texture_unit_count;
            }))
            return error(invalid_value);
        if (boolean) {
            for (auto& v : words)
                v = std::bit_cast<float>(std::int32_t(integral ? std::bit_cast<std::int32_t>(v) != 0 : v != 0));
        }
        auto base = shape.base_location;
        if (base < 0) {
            const auto& indexed = current->uniforms.at(location).name;
            const auto key = indexed.substr(0, indexed.rfind('['));
            base = current->remember_reflected_location(key, type, shape.size, 0, true);
            if (base < 0)
                return error(out_of_memory);
            current->reflection(location)->base_location = base;
        }
        const auto* previous = current->uniform_at(base);
        const bool integers = integral || boolean;
        if (previous && previous->type == type) {
            const auto unchanged = [&](const auto& data) {
                return data.size() >= offset + length &&
                    std::memcmp(data.data() + offset, words.data(), words.size_bytes()) == 0;
            };
            if (integers ? unchanged(previous->integers) : unchanged(previous->values))
                return;
        }
        group.worker->invalidate_uniforms(object);
        auto& value = current->uniforms.at(base);
        const auto total = std::size_t(shape.size) * components;
        if (integers) {
            value.integers.resize(total);
            std::memcpy(value.integers.data() + offset, words.data(), words.size_bytes());
            value.integer = value.integers.front();
        } else {
            value.values.resize(total);
            value.write_floats(words, offset);
        }
        value.type = type;
        value.rows = rows;
        value.columns = columns;
        value.sampler = sampler;
        value.boolean = boolean;
        value.array = shape.array;
        value.count = shape.size;
        value.value_count = total;
        return;
    }

    const auto name = u(1);
    const auto priority = context.parameters.at(eagl_gli::context_priority);
    auto* shader = objects.shader(name);
    auto* program = objects.program(name);
    switch (operation) {
    case Gl::GenerateMipmap: {
        if (u(1) != texture_2d)
            return error(invalid_enum);
        const auto& texture = context.bindings()[0];
        if (!texture || !texture->storage)
            return error(invalid_operation);
        if (wait_for_image(context, thread, texture->storage))
            return;
        if (!refresh_sampled_texture(group, *texture))
            return record_gpu_failure(context);
        if (const auto result = generate_texture_mipmaps(group.sampled_textures, texture->name, false))
            error(result);
        return;
    }
    case Gl::CompressedTexImage2D: {
        if (u(1) != texture_2d || u(3) < 0x8c00 || u(3) > 0x8c03)
            return error(invalid_enum);
        const auto& texture = context.bindings()[0];
        if (!texture)
            return error(invalid_operation);
        const auto level = u(2);
        if (level >= std::bit_width(maximum_texture_dimension) || u(6) ||
            u(4) > (maximum_texture_dimension >> level) || u(5) > (maximum_texture_dimension >> level) ||
            !std::has_single_bit(u(4)) || !std::has_single_bit(u(5)) || i(7) < 0)
            return error(invalid_value);
        const auto input = memory.read64(cpu.sp);
        if (!input)
            return error(invalid_value);
        auto pixels = unpack_gles_pvrtc(memory, u(4), u(5), u(3), u(7), *input);
        if (!pixels)
            return error(invalid_value);
        if (level) {
            group.sampled_textures.ensure_texture(texture->name);
            if (const auto result = group.sampled_textures.define_texture_2d(texture->name,
                    level, u(3), u(4), u(5), std::move(*pixels)))
                error(result);
            return;
        }
        auto image = make_storage(u(4), u(5), surface_pixel_format_rgba, *pixels);
        if (!image)
            return error(out_of_memory);
        if (!retire_image_view(texture->storage))
            return record_gpu_failure(context);
        image->internal_format = u(3);
        image->inverted_vertical = true;
        texture->storage = std::move(image);
        return;
    }
    case Gl::TexSubImage2D: {
        const auto slot = texture_binding(u(1));
        if (!slot || (*slot && u(2)))
            return error(invalid_enum);
        const auto& texture = context.bindings()[*slot];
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
        if (!level && image->iosurface && (wait_before_surface_write(context, thread, image) ||
                wait_for_image(context, thread, image)))
            return;
        const auto type = memory.read32(cpu.sp);
        const auto input = memory.read64(cpu.sp + 8U);
        if (!type || !input || !*input)
            return error(invalid_value);
        std::vector<std::uint32_t> pixels;
        const auto result = unpack_gles_texture_2d(memory, u(5), u(6), format, u(7),
            *type, *input, context.unpack, pixels,
            bitmap_row_bytes(memory, cpu, *input, level, u(5), u(6), u(7), *type));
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
        const auto slot = texture_binding(u(1));
        if (!slot || (*slot && u(2)))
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
        const auto& texture = context.bindings()[*slot];
        if (!texture)
            return error(invalid_operation);
        std::vector<std::uint32_t> pixels;
        const auto result = unpack_gles_texture_2d(memory, u(4), u(5), u(3), u(7),
            *type, *input, context.unpack, pixels,
            bitmap_row_bytes(memory, cpu, *input, level, width, height, u(7), *type));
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
        if (!retire_image_view(texture->storage))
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
    case Gl::ValidateProgram:
        if (!program)
            return error(shader ? invalid_operation : invalid_value);
        objects.validate(*program, programmable_texture_unit_count);
        return;
    case Gl::DetachShader: {
        if (!program || !objects.shader(u(2)))
            return error(invalid_value);
        const auto linked = program->linked;
        if (!objects.detach_shader(name, u(2)))
            return error(invalid_operation);
        program->linked = linked;
        if (!objects.shader(u(2))) {
            group.shader_logs.erase(u(2));
            group.compiled_shader_sources.erase(u(2));
        }
        return;
    }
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
        if (u(2) >= context.vao().vertices.size())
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
        program->validated = false;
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
        case validate_status: value = program->validated; break;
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
                    if (type == sampler_2d || type == sampler_rect || type == sampler_cube ||
                        type == int_type || type == bool_type) {
                        value.integers.reserve(std::min<std::size_t>(size, GlesProgramState::maximum_uniform_components));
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
    destination.max_anisotropy = texture.sampler.max_anisotropy;
    return true;
}

struct Arm64HostGles::LazySharedBatch : Arm64DisplayResources::ScanoutSource,
    std::enable_shared_from_this<LazySharedBatch> {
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
        std::shared_ptr<GlesWorkResult> native_result {};
        const std::shared_ptr<GlesWorkResult>& result() const
        {
            return receipt ? receipt->ticket->completion : native_result;
        }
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
        release_tickets(active_deferred, static_cast<unsigned>(unsettled.size()));
        if (staged_copy) {
            try {
                static_cast<void>(worker_owner->enqueue_discard(staged_key));
            } catch (...) {
                // The backend also owns its attachments through teardown.
            }
        }
    }

    void pop()
    {
        unsettled.pop_front();
        release_tickets(active_deferred);
    }

    void settle_locked()
    {
        while (!unsettled.empty()) {
            const auto& entry = unsettled.front();
            const auto& result = entry.result();
            if (!result->ready())
                break;
            // Native commands have no retry receipt. Only this locked ledger
            // consumes them, so seed publication also needs no call_once.
            const auto status = entry.receipt ? entry.receipt->settle() :
                result->succeeded() ? GlesDeferredDrawStatus::Drawn : GlesDeferredDrawStatus::Failed;
            if (!entry.receipt && result->succeeded())
                ++storage->deferred->seed;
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
        if (native && unsettled.empty())
            pending_scanout_draws.store(false, std::memory_order_relaxed);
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
        return unsettled.empty() ? nullptr : unsettled.back().result()->completion();
    }

    // The dispatcher admits no further writes during a seed lookup. A
    // concurrent page observer can retire the same entries under the mutex.
    bool settle_seed() override
    {
        settle_all();
        return healthy() && !publication_failed.load();
    }

    // The ledger cannot acquire another entry during publication or lookup.
    void settle_all()
    {
        std::unique_lock lock(ledger_mutex);
        settle_locked();
        if (!unsettled.empty()) {
            auto tail = unsettled.back().result();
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
    std::atomic<bool> pending_scanout_draws {};
    std::atomic<bool> published {};
    std::atomic<bool> cleanup_failed {}, publication_failed {};
    // The EGL attachment stays authoritative across swaps. Only the
    // presentation copy is FD-backed, so even a late CPU observer can use
    // ordinary EGL readback without transferring ownership to Vulkan.
    bool can_scanout {};
    bool sampled {};
    bool swapped {};
    std::shared_ptr<GlesValueResult<GlesProgramWorker::LinkedProgram>> copy_link;
    std::shared_ptr<GlesWorkResult> staged_copy;
    HostSurfaceKey staged_key {};
    std::uint64_t staged_sequence {};
    HostSurfaceKey attachment {};
    std::shared_ptr<Arm64DisplayResources::NativeImage> native;
    std::shared_ptr<const GlesWorkCompletion> native_export;
    std::shared_ptr<Arm64DisplayResources::NativeImage> prepare_scanout(const SurfaceStore&) override;

    SurfacePublicationGate::Key owner() const
    {
        return { storage->key.owner, storage->key.surface, reinterpret_cast<std::uintptr_t>(context) };
    }

    bool generation_current() const
    {
        const auto& shared = *storage->iosurface;
        const auto* tracker = SurfaceStore::shared_page_tracker(shared);
        return cpu_generation && tracker && tracker->usable() &&
            tracker->generation() == cpu_generation &&
            SurfaceStore::shared_page_publication_gate(shared) == gate;
    }

    bool matches_view(const Storage& view, SurfacePublicationGate* backing) const
    {
        // Reattaching an IOSurface creates a new GL view. Continue using the
        // original EGL key only for the same full allocation and row order.
        return gate == backing && inverted == view.inverted_vertical &&
            (storage.get() == &view || (storage->deferred == view.deferred &&
                storage->width == view.width && storage->height == view.height &&
                generation_current() && SurfaceStore::same_argb_backing(*storage->iosurface, *view.iosurface)));
    }

    using Pending = std::shared_ptr<const GlesWorkCompletion>;
    static bool completed(const GlesWorkResult& result, Pending* pending)
    {
        if (!pending) {
            wait_for_lazy_ticket(result);
            return true;
        }
        if (result.ready())
            return true;
        *pending = result.completion();
        return false;
    }

    // Program zero is reserved by GLES (guest names start at one). A
    // nearest, undithered copy preserves all four normalized byte channels.
    bool link_copy(Pending* pending)
    {
        if (worker_owner->contains(0)) {
            copy_link.reset();
            return true;
        }
        if (!copy_link)
            copy_link = worker_owner->enqueue_link(0,
                "attribute vec2 p; varying highp vec2 uv;"
                "void main(){gl_Position=vec4(p,0.,1.);uv=(p+1.)*.5;}",
                "precision highp float; varying highp vec2 uv; uniform highp sampler2D tex;"
                "void main(){gl_FragColor=texture2D(tex,uv);}", { { "p", 0 } });
        if (!copy_link || !completed(*copy_link->completion, pending))
            return false;
        auto link = std::move(copy_link);
        if (!link->completion->succeeded() || !link->value.result.linked)
            return false;
        worker_owner->record_program(0, true);
        return true;
    }

    // On first presentation move the one deferred attachment into a
    // persistent, independently addressable EGL FBO. Subsequent swaps copy
    // that FBO directly into a private FD image in one FIFO transaction.
    std::shared_ptr<GlesWorkResult> copy_attachment(const SurfaceStore& surfaces,
        HostSurfaceKey destination, bool to_scanout)
    {
        static const GlesProgramState::Program uniforms;
        static constexpr std::array quad { -1.F, -1.F, 1.F, -1.F, -1.F, 1.F, 1.F, 1.F };
        GlesProgramDraw copy;
        copy.state = &uniforms;
        copy.vertex_count = 4;
        copy.dither_enabled = false;
        auto& position = copy.attributes.emplace_back();
        position.size = 2;
        position.type = float_type;
        position.stride = 2 * sizeof(float);
        position.buffer = std::as_bytes(std::span { quad });
        GlesRasterState state;
        state.viewport_width = storage->width;
        state.viewport_height = storage->height;
        DisplayFrame frame { storage->width, storage->height, 0, {} };
        if (to_scanout) {
            // Resident targets are sampled in canonical CPU row order.
            static const auto resources = [] {
                GlesResourceStore store;
                store.ensure_texture(1);
                auto& texture = *store.texture(1);
                texture.target = texture_2d;
                texture.min_filter = texture.mag_filter = nearest;
                texture.wrap_s = texture.wrap_t = clamp_to_edge;
                return store;
            }();
            state.resources = &resources;
            state.render_target_inverted_vertical = true;
            copy.textures[0] = 1;
            copy.resident_sample_targets[0] = attachment;
        } else {
            // A deferred texture lease exposes the producer's GL row order.
            state.render_target_inverted_vertical = inverted;
            if (!worker_owner->sample_deferred(copy, 0, { nearest, nearest, clamp_to_edge, clamp_to_edge },
                    *worker_owner, storage->key, last_drawn_sequence, frame.width, frame.height, inverted))
                return {};
            // The ordinary renderer requires storage on the first draw.
            // This initialization happens once per ring buffer.
            frame.pixels.resize(std::size_t { frame.width } * frame.height);
            auto prepared = worker_owner->prepare_cpu_draw(frame, destination, copy, triangle_strip,
                state, 0, surfaces);
            return prepared ? worker_owner->enqueue_draw(prepared) : nullptr;
        }
        std::size_t bytes {};
        auto prepared = worker_owner->prepare_draw(frame, destination, copy, triangle_strip, state,
            0, bytes, true, true, surfaces, GlesProgramWorker::TargetCapture::PrivateFifo);
        return prepared ? worker_owner->enqueue_private_draw(prepared, native->renderer, native->surface, native)
                        : nullptr;
    }

    bool promote(const SurfaceStore& surfaces, Pending* pending = nullptr)
    {
        if (!can_scanout || !generation_current())
            return false;
        if (pending) {
            if ((*pending = pending_tail()))
                return false;
        } else {
            settle_all();
        }
        if (!healthy() || !confirmed.load() || !link_copy(pending))
            return false;
        // The gate is released across cooperative waits. Another writer
        // may have advanced the sequence, or a CPU observer may have won.
        if (staged_copy && staged_sequence != last_drawn_sequence) {
            static_cast<void>(worker_owner->enqueue_discard(staged_key));
            staged_copy.reset();
        }
        if (!staged_copy) {
            staged_sequence = last_drawn_sequence;
            staged_key = { allocate_gles_renderer_owner(), 1 };
            staged_copy = copy_attachment(surfaces, staged_key, false);
        }
        if (!staged_copy || !completed(*staged_copy, pending))
            return false;
        if (!staged_copy->succeeded()) {
            static_cast<void>(worker_owner->enqueue_discard(staged_key));
            staged_copy.reset();
            return false;
        }
        auto image = Arm64DisplayResources::create_native_image(storage->renderer,
            { storage->width, storage->height }, PerfSurfaceKind::GlesRenderTarget);
        if (!image)
            return false;
        // Only release the exact predecessor once the copy has succeeded.
        const std::lock_guard lock(lazy_drain_mutex());
        auto discard = worker_owner->enqueue_discard_deferred_cpu(storage->key, last_drawn_sequence);
        if (discard)
            wait_for_lazy_ticket(*discard);
        if (!discard || !discard->succeeded())
            return false;
        attachment = staged_key;
        staged_copy.reset();
        native = std::move(image);
        baseline.reset();
        return true;
    }

    bool export_native(const SurfaceStore& surfaces) noexcept
    try {
        if (!native_export) {
            // A prepared sampler can outlive this swap and may still be
            // waiting for FIFO admission. Never overwrite its exact image.
            if (native.use_count() > 1) {
                auto next = Arm64DisplayResources::create_native_image(storage->renderer,
                    { storage->width, storage->height }, PerfSurfaceKind::GlesRenderTarget);
                if (!next)
                    return false;
                native = std::move(next);
            }
            auto result = copy_attachment(surfaces, native->surface->key(), true);
            if (!result)
                return false;
            native_export = result->completion();
        }
        return true;
    } catch (const std::exception&) {
        return false;
    }

    bool finish_native(const SurfaceStore& surfaces)
    {
        const bool queued = export_native(surfaces);
        settle_all();
        if (!queued && !export_native(surfaces))
            return false;
        while (!native_export->ready()) {
            const auto epoch = gles_completion_generation();
            if (!native_export->ready())
                wait_gles_host_activity(epoch, std::chrono::milliseconds(100));
        }
        return healthy() && native_export->surface_generation();
    }

    bool drain_native(const SurfacePublicationGate::Publication& authority)
    {
        const Arm64Timer sync { Arm64Phase::Readback, true };
        // Revoke this generation only. The next producer must acquire a
        // clean gate against the post-publication CPU generation.
        native->current.store(false, std::memory_order_release);
        bool ok = false;
        try {
            const auto bytes = std::size_t { storage->width } * storage->height * sizeof(std::uint32_t);
            auto read = std::move(native_readback);
            if (!read) {
                storage->deferred->cpu_consumer.store(true, std::memory_order_relaxed);
                read = worker_owner->enqueue_readback(attachment, bytes);
            }
            settle_all();
            for (int attempt = 0; !read && healthy() && attempt < 50; ++attempt) {
                read = worker_owner->enqueue_readback(attachment, bytes);
                if (!read) {
                    const auto epoch = gles_completion_generation();
                    wait_gles_host_activity(epoch, std::chrono::milliseconds(1));
                }
            }
            if (read)
                wait_for_lazy_ticket(*read);
            if ((!read || !read->succeeded()) && healthy() && native_export) {
                while (!native_export->ready()) {
                    const auto epoch = gles_completion_generation();
                    if (!native_export->ready())
                        wait_gles_host_activity(epoch, std::chrono::milliseconds(10));
                }
            }
            if (read && read->succeeded() && healthy()) {
                ok = SurfaceStore::publish_deferred_shared_argb(*storage->iosurface,
                    std::move(read->frame.pixels), { 0, 0, storage->width, storage->height }, authority);
            } else if (healthy() && native_export && native_export->ready() &&
                native_export->surface_generation() &&
                native_export->surface_generation() == native->surface->pixel_generation()) {
                // Ordinary readback credit can be exhausted. A completed
                // canonical export of this exact draw is also authoritative.
                DisplayFrame frame;
                if (native->renderer->read_surface(*native->surface, frame) &&
                    frame.width == storage->width && frame.height == storage->height)
                    ok = SurfaceStore::publish_deferred_shared_argb(*storage->iosurface,
                        std::move(frame.pixels), { 0, 0, storage->width, storage->height }, authority);
            }
            if (!read)
                cleanup_failed.store(!worker_owner->enqueue_discard(attachment));
        } catch (...) {
            // No observer may fall through to stale guest pages.
        }
        if (!ok) {
            if (auto errors = error.lock())
                errors->record_gpu_failure(publication_order);
        }
        if (ok)
            storage->deferred->published_seed = storage->deferred->seed.load();
        publication_failed.store(!ok, std::memory_order_release);
        published.store(ok, std::memory_order_release);
        return ok;
    }

    // Submit immediately behind the accepted tail. Waiting for retirement
    // first lets unrelated command bursts get ahead of the read. The worker
    // checks the exact sequence, including a CPU bootstrap fallback.
    bool start_readback()
    try {
        if (native) {
            const auto bytes = std::size_t { storage->width } * storage->height * sizeof(std::uint32_t);
            native_readback = worker_owner->enqueue_readback(attachment, bytes);
            return bool(native_readback);
        }
        queued_sequence = last_sequence.load();
        queued_readback = worker_owner->enqueue_deferred_cpu_readback(storage->key,
            queued_sequence, storage->width, storage->height,
            GlesProgramWorker::ReadbackCredit::Ordinary);
        return bool(queued_readback);
    } catch (const std::exception&) {
        return false;
    }

    // Only the dispatcher writes the completion. The gate exclusively owns
    // the payload after sealing, even if a page fault beats the continuation.
    bool queue_readback(SurfacePublicationGate::Draw& reservation)
    {
        if (readback_completion || !reservation.inherits_pending() ||
            !generation_current() || !healthy() || !start_readback())
            return false;
        readback_completion = native ? native_readback->completion() : queued_readback->completion->completion();
        reservation.seal_for_readback();
        return true;
    }

    bool publish_pixels(const SurfaceStore::SharedPages& shared,
        const SurfacePublicationGate::Publication& authority, bool& cleanup_error,
        std::uint64_t& published_sequence)
    {
        auto ticket = std::move(queued_readback);
        // A rejected successor leaves its last committed predecessor live.
        // A speculative read of the rejected sequence cannot consume it.
        if (ticket && queued_sequence != last_drawn_sequence)
            ticket.reset();
        // Ordinary results already own their credit. Never hold the global
        // emergency-drain mutex across their GPU wait or CPU scatter.
        if (ticket && !failed_sequence && last_drawn_sequence) {
            wait_for_lazy_ticket(*ticket->completion);
            if (ticket->completion->succeeded()) {
                const auto& area = ticket->value;
                auto& frame = ticket->completion->frame;
                if (!area.width && !area.height && frame.pixels.empty())
                    return true;
                const auto coverage = frame.width == area.width && frame.height == area.height
                    ? frame.coverage : std::nullopt;
                if (!SurfaceStore::publish_deferred_shared_argb(shared,
                        std::move(frame.pixels), area, authority, coverage))
                    return false;
                published_sequence = last_drawn_sequence;
                return true;
            }
        }
        // Failed reads still require serialized, sequence-checked discard.
        return drain_lazy_shared_draw(last_drawn_sequence, failed_sequence, *worker_owner,
            storage->key, shared, storage->width, storage->height, authority, &cleanup_error,
            &published_sequence, std::move(ticket));
    }

    // Written under the draw reservation, consumed exclusively by the gate.
    std::shared_ptr<GlesValueResult<HostRectangle>> queued_readback;
    std::uint64_t queued_sequence {};
    std::shared_ptr<GlesWorkResult> native_readback;
    // The serial dispatcher polls only the status, never the pixel payload.
    std::shared_ptr<const GlesWorkCompletion> readback_completion;
};

struct Arm64HostGles::LazySharedStream {
    // Bound the number of resident unpublished attachments independently.
    static constexpr std::size_t max_pending_batches = 16;
    // Rotating buffers keep their canonical GPU image after the worker
    // moves on. The page gate is still the sole CPU publication authority.
    std::array<std::shared_ptr<LazySharedBatch>, max_pending_batches> resident;
    std::uint64_t sequence {};
    std::mutex mutex;
    std::map<const GlesProgramWorker*, std::shared_ptr<LazySharedBatch>> active;

    std::shared_ptr<LazySharedBatch> current(const GlesProgramWorker* worker) const
    {
        auto it = active.find(worker);
        return it == active.end() ? nullptr : it->second;
    }

    // A worker has one deferred EGL slot plus independent display FBOs.
    // Preserve the deferred producer when a display draw samples it.
    template<class Visit>
    void for_context(const Context& context, Visit visit) const
    {
        for (const auto& [_, batch] : active)
            if (batch && batch->context == &context)
                visit(batch);
        for (const auto& batch : resident)
            if (batch && batch->context == &context && !batch->published.load())
                visit(batch);
    }

    bool park(const std::shared_ptr<LazySharedBatch>& batch)
    {
        for (auto& slot : resident) {
            if (!slot || slot->published.load() || slot->publication_failed.load()) {
                slot = batch;
                active.erase(batch->worker_owner.get());
                return true;
            }
        }
        return false;
    }

    // Keep the batch visible and alive while the gate waits on the render FIFO.
    bool drain(std::unique_lock<std::mutex>& lock, std::shared_ptr<LazySharedBatch> batch)
    {
        lock.unlock();
        // A different observer may have published and a new producer may
        // already own the same pages. Never drain that successor by mistake.
        const bool ok = batch->published.load() ||
            (!batch->publication_failed.load() && bool(batch->gate->cpu_access()));
        lock.lock();
        batch->settle_ready();
        const auto* worker = batch->worker_owner.get();
        if (current(worker) == batch)
            active.erase(worker);
        for (auto& item : resident)
            if (item == batch)
                item.reset();
        if (!ok)
            std::fprintf(stderr, "Deferred IOSurface publication failed (surface %u%s)\n",
                batch->storage->iosurface->mapping.metadata.id,
                batch->cleanup_failed.load(std::memory_order_acquire) ? ", GPU cleanup failed" : "");
        return ok;
    }

    bool has_room()
    {
        if (active.size() >= max_pending_batches)
            std::erase_if(active, [](const auto& item) {
                return !item.second || item.second->published.load() || item.second->publication_failed.load();
            });
        return active.size() < max_pending_batches;
    }

    // Resolve an eviction before staging a new draw. If another task takes
    // the slot while admission is parked, submit can still use ordinary
    // output without synchronously draining an unrelated producer.
    bool wait_for_room(Arm64HostGles& host, Context& context, std::uint32_t thread,
        const GlesProgramWorker* worker, const GlesProgramDraw& draw)
    {
        std::shared_ptr<LazySharedBatch> oldest;
        {
            const std::lock_guard lock(mutex);
            if (has_room())
                return false;
            for (const auto& [owner, batch] : active) {
                if (owner != worker && !batch->superseded && !owner->sampled_by(draw) &&
                    batch->gate->pending_for(batch->owner()) &&
                    (!oldest || batch->last_used < oldest->last_used))
                    oldest = batch;
            }
        }
        return oldest && host.wait_for_publication(context, thread, oldest);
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
        if ((lazy_batch || has_room()) &&
            current(group.worker.get()) == lazy_batch) {
            using Gate = SurfacePublicationGate;
            auto batch = lazy_batch;
            if (!batch) {
                batch = std::make_shared<LazySharedBatch>(target, group.worker,
                    &context, lazy_baseline, gate);
                batch->cpu_generation = surface_generation;
                batch->can_scanout = group.shared_targets;
            }
            const auto width = target->width;
            const auto height = target->height;
            const auto key = batch->storage->key;
            Gate::Drain drain;
            if (!lazy_batch)
                drain = [weak_batch = std::weak_ptr(batch), width, height](const Gate::Publication& authority) {
                    const auto active = weak_batch.lock();
                    if (!active)
                        return false;
                    if (active->native)
                        return active->drain_native(authority);
                    bool ok = false;
                    bool cleanup_failed = false;
                    std::uint64_t published_sequence = 0;
                    const auto& shared = *active->storage->iosurface;
                    try {
                        const Arm64Timer sync { Arm64Phase::Readback, true };
                        if (!active->queued_readback) {
                            active->storage->deferred->cpu_consumer.store(true, std::memory_order_relaxed);
                            // A first page fault has no continuation. Get an
                            // ordinary FIFO slot before waiting on the ledger.
                            active->start_readback();
                        }
                        active->settle_all();
                        if (active->rollback_image)
                            active->queued_readback.reset(); // The failed successor owns no pixels.
                        if (active->rollback_image && active->failed_sequence) {
                            // Discard only the failed destination. Cleanup of
                            // this backend cannot invalidate the old image.
                            static_cast<void>(drain_lazy_shared_draw(0, active->failed_sequence,
                                *active->worker_owner, active->storage->key, shared, width, height,
                                authority, &cleanup_failed));
                        }
                        const auto& source = active->rollback_image ? active->rollback_image : active;
                        ok = source->publish_pixels(shared, authority, cleanup_failed, published_sequence);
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
                    if (ok && !active->rollback_image && active->healthy())
                        active->storage->deferred->published_seed = active->storage->deferred->seed.load();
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
                    if (!other || other->native || other->superseded || other->gate != gate || other->published.load() ||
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
                if (batch->rollback_image || !reserve_ticket(active_deferred))
                    return false;
                try {
                    batch->unsettled.push_back({ next, context.id, asynchronous });
                } catch (...) {
                    release_tickets(active_deferred);
                    throw;
                }
                const auto rollback = [&] {
                    batch->unsettled.pop_back();
                    release_tickets(active_deferred);
                    if (!lazy_batch)
                        active.erase(group.worker.get());
                };
                try {
                    if (!lazy_batch)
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
                // Never lease the previous attachment while a newer
                // accepted command is still waiting on the FIFO.
                batch->last_sequence.store(next->ticket->completion->sequence());
                batch->last_used = ++sequence;
                if (!lazy_batch) {
                    active.at(group.worker.get()) = batch;
                    target->deferred->producer = batch;
                    reservation.accept(std::move(drain), owner);
                }
                // Inherited reservations restore Pending on scope exit.
                // Their original callback already follows the batch ledger.
                context.last_shared_write = target;
                lazy_batch = std::move(batch);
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

// An EGL worker has a single deferred slot. A sampled window can outlive
// that slot when the producer rotates buffers. Use the same independent FBO
// as scanout without assigning a display role to the window.
bool Arm64HostGles::preserve_sample(Context& context, std::uint32_t thread,
    Arm64DisplayResources& display, const std::shared_ptr<LazySharedBatch>& batch)
{
    const auto& group = sharegroups_.at(context.sharegroup);
    if (!batch || batch->native || batch->readback_completion || !batch->can_scanout || batch->published.load() ||
        batch->publication_failed.load() || !group.fd_targets ||
        !group.worker->shares_target_with(*batch->storage->renderer))
        return false;
    auto& stream = lazy_shared_stream();
    {
        const std::lock_guard lock(stream.mutex);
        // Keep half the resident budget available to real display buffers.
        std::size_t occupied = 0, offscreen = 0;
        for (const auto& slot : stream.resident) {
            if (slot && !slot->published.load() && !slot->publication_failed.load()) {
                ++occupied;
                if (!slot->storage->deferred->scanout)
                    ++offscreen;
            }
        }
        if (batch->superseded || stream.current(batch->worker_owner.get()) != batch ||
            occupied == stream.resident.size() ||
            (!batch->storage->deferred->scanout && offscreen >= stream.resident.size() / 2))
            return false;
    }
    auto reservation = batch->gate->try_begin_draw(batch->owner(), [] { return false; });
    if (!reservation)
        return false;
    LazySharedBatch::Pending pending;
    if (batch->promote(display.surface_store(), &pending)) {
        const std::lock_guard lock(stream.mutex);
        stream.park(batch);
    }
    if (!pending)
        return false;
    wait_for_program(thread, context, [pending] { return pending->ready(); });
    host_call_->blocked_on = std::move(pending);
    host_call_->retry_instruction = true;
    return true;
}

bool Arm64HostGles::set_image_orientation(const std::shared_ptr<Storage>& image, bool inverted)
{
    if (image->inverted_vertical == inverted)
        return true;
    // The batch snapshots its original orientation. matches_view and
    // submit_scanout reject a differently oriented successor, and samplers
    // use the canonical export for a flip. Changing metadata reads no bytes.
    if (image->iosurface && any_surface_gate(*image->iosurface, [](auto& gate) { return gate.failed(); }))
        return false;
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

bool Arm64HostGles::retire_image_view(const std::shared_ptr<Storage>& image)
{
    // Even the last GL name can go away while its allocation is retained
    // by the stream. Its gate and any accepted texture leases remain live.
    if (image && image->deferred && image->iosurface) {
        if (auto* gate = SurfaceStore::shared_page_publication_gate(*image->iosurface))
            return !gate->failed();
    }
    return publish_image(image);
}

bool Arm64HostGles::wait_for_image(Context& context, std::uint32_t thread,
    const std::shared_ptr<Storage>& image)
{
    if (!image || !image->deferred)
        return false;
    auto batch = std::dynamic_pointer_cast<LazySharedBatch>(image->deferred->producer.lock());
    if (!batch || batch->published.load() || batch->publication_failed.load())
        return false;
    image->deferred->cpu_consumer.store(true, std::memory_order_relaxed);
    return wait_for_publication(context, thread, batch);
}

bool Arm64HostGles::wait_for_publication(Context& context, std::uint32_t thread,
    const std::shared_ptr<LazySharedBatch>& batch)
{
    if (!batch || batch->superseded || batch->published.load() || batch->publication_failed.load())
        return false;
    if (wait_before_surface_write(context, thread, batch->storage))
        return true;

    // Join a sealed read directly, including a flush prediction. A miss
    // may wait for an accepted producer, never for an unsubmitted read.
    if (!batch->readback_completion) {
        auto reservation = batch->gate->try_begin_draw(batch->owner(), [] { return false; });
        if (!reservation)
            return false;
        if (!batch->queue_readback(reservation)) {
            auto tail = batch->pending_tail();
            if (!tail)
                return false; // Caller still owns the synchronous fallback.
            wait_for_program(thread, context, [tail] { return tail->ready(); });
            host_call_->blocked_on = std::move(tail);
            host_call_->retry_instruction = true;
            return true;
        }
    }

    const auto complete = [batch, ticket = batch->readback_completion] {
        if (!ticket->ready())
            return false;
        if (!batch->published.load() && !batch->publication_failed.load())
            static_cast<void>(batch->gate->cpu_access());
        return true;
    };
    if (complete())
        return false;
    try {
        wait_for_program(thread, context, complete);
    } catch (...) {
        // The read was accepted. Do not strand its result credit if the
        // dispatcher cannot allocate a continuation.
        static_cast<void>(batch->gate->cpu_access());
        throw;
    }
    host_call_->blocked_on = batch->readback_completion;
    host_call_->retry_instruction = true;
    return true;
}

bool Arm64HostGles::publish_context(const Context& context, bool failed_only)
{
    return drain_lazy_shared(nullptr, &context, failed_only);
}

bool Arm64HostGles::wait_for_context_images(Context& context, std::uint32_t thread)
{
    auto& stream = lazy_shared_stream();
    std::shared_ptr<LazySharedBatch> next;
    {
        const std::lock_guard lock(stream.mutex);
        stream.for_context(context, [&](const auto& batch) {
            if (!next && !batch->superseded && !batch->published.load() && !batch->publication_failed.load())
                next = batch;
        });
    }
    return next && wait_for_publication(context, thread, next);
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
    auto& stream = lazy_shared_stream();
    const std::lock_guard lock(stream.mutex);
    stream.for_context(context, [&](const auto& batch) {
        if (!batch->superseded && !batch->published.load() &&
            (!batch->native || !batch->native->current.load()) &&
            (!producer || batch->last_sequence.load() > producer->last_sequence.load()))
            producer = batch;
    });
    if (producer)
        reserved = producer->gate->reserve_swap(producer->owner());
}

std::shared_ptr<Arm64DisplayResources::NativeImage>
Arm64HostGles::LazySharedBatch::prepare_scanout(const SurfaceStore& surfaces)
{
    if (published.load() || publication_failed.load() || !can_scanout || !generation_current())
        return {};
    if (native && native->current.load(std::memory_order_acquire))
        return native;
    // SwapEnd may precede the GLI signal or consume its still-reserved
    // producer inline. Only release a reservation we acquired ourselves.
    SwapPublication swap;
    swap.surfaces = &surfaces;
    swap.producer = shared_from_this();
    swap.reserved = gate->reserve_swap(owner());
    return swap.publish_native() ? native : nullptr;
}

bool Arm64HostGles::SwapPublication::publish_native() const
{
    auto& batch = *producer;
    auto reservation = batch.gate->try_begin_swap_readback(batch.owner());
    if (!reservation)
        return bool(batch.gate->cpu_access());
    if (!batch.native) {
        if (!batch.promote(*surfaces))
            return false;
        auto& stream = lazy_shared_stream();
        const std::lock_guard lock(stream.mutex);
        if (!stream.park(producer))
            return false;
    }
    if (!batch.finish_native(*surfaces))
        return false;
    batch.native->current.store(true, std::memory_order_release);
    return true;
}

bool Arm64HostGles::SwapPublication::publish(const Context& context) const
{
    // Missing an ordinary prefetch credit must not force an unscheduled
    // emergency read of a window at the signal boundary.
    if (producer && reserved && !producer->readback_completion &&
        (producer->can_scanout || !producer->storage->deferred->scanout)) {
        if (producer->native && producer->storage->deferred->scanout) {
            if (publish_native())
                return true;
            // A failed presentation copy leaves the EGL source intact.
            // Let the original gate provide the synchronized CPU fallback.
        } else {
            // The signal can precede SwapEnd. Keep the confirmed EGL texture
            // available to samplers until a layer or CPU observer needs it.
            producer->settle_all();
            if (producer->healthy() && producer->confirmed.load() && !producer->gate->failed()) {
                producer->swapped = true;
                return true;
            }
        }
    }
    if (producer) {
        auto& stream = lazy_shared_stream();
        std::unique_lock lock(stream.mutex);
        return stream.drain(lock, producer);
    }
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
    const auto pending_private = private_tail && !private_tail->ready() ? private_tail : nullptr;
    // An earlier observer can have sealed the gate before reserve_swap.
    // Join its exact ticket even when that observer owns publication.
    if (producer && producer->readback_completion) {
        if (!producer->readback_completion->ready())
            return producer->readback_completion;
        return pending_private;
    }
    if (!reserved)
        return pending_private;
    // The reservation spans both waits. CPU observers may claim publication
    // in between, in which case their drain owns the readback exclusively.
    auto& batch = *producer;
    if (batch.native && batch.storage->deferred->scanout) {
        auto reservation = batch.gate->try_begin_swap_readback(batch.owner());
        if (!reservation)
            return pending_private;
        // The FIFO orders the export behind every accepted draw. No
        // intermediate host wake is needed just to submit the handoff.
        if (batch.export_native(*surfaces) && !batch.native_export->ready())
            return batch.native_export;
        if (auto tail = batch.pending_tail())
            return tail;
        return pending_private;
    }
    // CPU predictions are handled at flush. Only a display without a
    // native handoff must start a read at the signal itself.
    if (batch.storage->deferred->scanout && !batch.can_scanout) {
        auto reservation = batch.gate->try_begin_swap_readback(batch.owner());
        if (reservation && batch.queue_readback(reservation)) {
            if (arm64_perf_detail)
                ++arm64_perf_detail->swap_readbacks;
            return batch.readback_completion->ready() ? pending_private : batch.readback_completion;
        }
    }
    return pending_private ? pending_private : batch.pending_tail();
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
        stream.for_context(context, [&](const auto& batch) {
            const std::lock_guard ledger(batch->ledger_mutex);
            failed |= batch->batch_failed || batch->batch_rejected || batch->publication_failed.load();
            for (const auto& entry : batch->unsettled)
                dependencies.push_back(entry.result()->completion());
        });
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
    // Switching a worker to another draw target does not observe previously
    // submitted buffers. Teardown and explicit context drains still own them.
    if (!worker) {
        // Exec/exit can request the entire registry. Submit the reads in
        // consumption order before waiting, so later GPU transfers can run
        // during earlier page scatters. Stop at the first credit miss.
        if (!failed_only) {
            const auto queue = [&](const auto& batch) {
                if (!batch || (observing_context && batch->context != observing_context) ||
                    batch->superseded || batch->published.load() || batch->publication_failed.load() ||
                    batch->readback_completion)
                    return true;
                auto reservation = batch->gate->try_begin_draw(batch->owner(), [] { return false; });
                return reservation && batch->queue_readback(reservation);
            };
            if (std::ranges::all_of(stream.resident, queue)) {
                for (const auto& [_, batch] : stream.active)
                    if (!queue(batch))
                        break;
            }
        }
        for (auto& slot : stream.resident) {
            if (!slot)
                continue;
            if (slot->published.load()) {
                slot.reset();
                continue;
            }
            if ((!observing_context || slot->context == observing_context) &&
                (!failed_only || slot->publication_failed.load()) && !stream.drain(lock, slot))
                ok = false;
        }
    }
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
        release_tickets(active_private);
    }
}

template<class Submit>
bool Arm64HostGles::pipeline_private(Sharegroup& group, Context& context,
    const std::shared_ptr<Storage>& target, Submit&& submit)
{
    if (!reserve_ticket(active_private))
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
        release_tickets(active_private);
        throw;
    }
    release_tickets(active_private);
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

void Arm64HostGles::prefetch_cpu_image(const Context& context)
{
    // A true page reader may never issue a GLI swap. Give one prediction
    // per task an ordinary result credit and let the CPU run past glFlush.
    if (cpu_prefetch_)
        return;
    const auto image = context.last_shared_write.lock();
    if (!image || !image->deferred || image->deferred->scanout ||
        !image->deferred->cpu_consumer.load(std::memory_order_relaxed))
        return;
    auto batch = std::dynamic_pointer_cast<LazySharedBatch>(image->deferred->producer.lock());
    if (!batch || batch->context != &context || batch->native || batch->sampled ||
        batch->published.load() || batch->publication_failed.load() || batch->readback_completion)
        return;
    // Readback itself closes the gate to draws and leases. Never create
    // a swap reservation at flush, which may have no matching GLI signal.
    auto reservation = batch->gate->try_begin_draw(batch->owner(), [] { return false; });
    if (reservation && batch->queue_readback(reservation)) {
        pipeline_tail_ = batch->readback_completion;
        cpu_prefetch_ = std::move(batch);
    }
}

void Arm64HostGles::reap_completed_pipelined_work()
{
    if (cpu_prefetch_ && cpu_prefetch_->readback_completion->ready()) {
        auto batch = std::move(cpu_prefetch_);
        // A matching swap joins the ticket and publishes inline with its
        // signal. A different swap does not affect this readback.
        if ((!pending_swap_ || pending_swap_->publication.producer != batch) &&
            !batch->published.load() && !batch->publication_failed.load() && !batch->gate->draining())
            static_cast<void>(batch->gate->cpu_access());
    }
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
        for (const auto& batch : stream.resident)
            if (batch && batch->pending_scanout_draws.load(std::memory_order_relaxed))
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
    bool pending = false;
    stream.for_context(context, [&](const auto& batch) {
        pending |= !batch->settle_ready() || !batch->healthy() || batch->publication_failed.load();
    });
    return pending;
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
    // Flush only submits work. Draw retirement and seed updates are owned
    // by the pipeline poller. Only GetError needs to inspect every ledger.
    if (!wait)
        return false;
    const auto it = sharegroups_.find(context.sharegroup);
    if (it == sharegroups_.end() || !it->second.worker)
        return false;
    auto& stream = lazy_shared_stream();
    std::shared_ptr<LazySharedBatch> batch;
    bool failed = false;
    {
        const std::lock_guard lock(stream.mutex);
        stream.for_context(context, [&](const auto& candidate) {
            if (!candidate->settle_ready()) {
                if (!batch || candidate->last_sequence.load() > batch->last_sequence.load())
                    batch = candidate;
            } else if (!candidate->healthy()) {
                failed = true;
            }
        });
    }
    if (!batch) {
        if (failed && !publish_context(context))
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
        return std::ranges::any_of(group.pending_private_draws,
            [&](const auto& entry) { return entry.context_id == context.id; });
    case Gl::FinishObjectApple:
        return true; // A named texture can have a different sharegroup issuer.
    case Gl::ResolveMultisampleFramebufferAPPLE: return true;
    case Gl::GenerateMipmap:
    case Gl::CompressedTexImage2D:
    case Gl::TexImage2D:
    case Gl::TexSubImage2D: {
        const auto slot = texture_binding(static_cast<std::uint32_t>(cpu.x[1]));
        return slot && bound(context.bindings()[*slot]);
    }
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
        const auto fb = context.framebuffers.find(context.read_framebuffer);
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

// Presented and retained sampler backings have persistent EGL attachments.
// Its gate and ledger suffice for admission without locking the registry.
bool Arm64HostGles::submit_scanout(Sharegroup& group, Context& context, std::uint32_t thread,
    Arm64DisplayResources& display, SurfacePublicationGate* gate, const std::shared_ptr<Storage>& target,
    const GlesProgramDraw& draw, const GlesRasterState& raster, std::uint32_t mode)
{
    if (!gate || !group.shared_targets || !target->deferred ||
        draw.clear_attachments)
        return false;
    auto* worker = group.worker.get();
    auto batch = std::dynamic_pointer_cast<LazySharedBatch>(target->deferred->producer.lock());
    if (!batch || !batch->native || batch->gate != gate || batch->context != &context ||
        batch->published.load() || batch->publication_failed.load() || !batch->generation_current() ||
        batch->inverted != target->inverted_vertical || batch->worker_owner != group.worker)
        return false;
    const auto key = batch->attachment;
    std::shared_ptr<GlesProgramWorker::PreparedDraw> prepared;
    std::size_t bytes {};
    if (!draw.clear_argb) {
        try {
            prepared = worker->prepare_draw(*batch->empty_baseline, key, draw, mode, raster, thread, bytes,
                false, false, display.surface_store());
        } catch (const std::length_error&) {
            return false;
        }
        if (prepared && !worker->inputs_ready(prepared) &&
            !worker->defer_shared_inputs(prepared, renderer_, nullptr))
            return false;
    }

    const auto retry = [&] {
        if (arm64_perf_detail && !draw.clear_argb)
            ++arm64_perf_detail->draw_admission_waits;
        wait_for_program(thread, context, [batch, bytes] {
            batch->settle_ready();
            return draw_capacity(bytes);
        });
        host_call_->retry_instruction = true;
        return true;
    };
    if (!draw.clear_argb && !prepared)
        return retry();

    // Reopen only the exact pending gate. The existing drain follows
    // this batch's ledger, so it needs no replacement on each draw.
    auto reservation = gate->try_begin_draw(batch->owner(), [] { return false; });
    if (!reservation)
        return false;
    std::unique_lock ledger(batch->ledger_mutex);
    batch->settle_locked();
    if (batch->batch_failed || batch->batch_rejected)
        return false;
    if (!reserve_ticket(active_deferred))
        return retry();
    const auto before = batch->unsettled.size();
    const auto rollback = [&] {
        if (batch->unsettled.size() > before)
            batch->unsettled.pop_back();
        release_tickets(active_deferred);
    };
    std::shared_ptr<GlesWorkResult> result;
    try {
        batch->unsettled.push_back({ {}, context.id, true, context.next_error_sequence });
        if (prepared) {
            result = worker->enqueue_draw(prepared);
        } else {
            const auto channel = [&](unsigned shift) {
                return static_cast<float>((*draw.clear_argb >> shift) & 255U) / 255.0F;
            };
            result = worker->enqueue_clear(key, { channel(16), channel(8), channel(0), channel(24) },
                raster.color_mask, raster.scissor_enabled, raster.scissor_box, thread);
        }
    } catch (...) {
        rollback();
        throw;
    }
    if (!result) {
        rollback();
        return retry();
    }
    batch->publication_order = context.next_error_sequence++;
    batch->last_sequence.store(result->sequence());
    batch->pending_scanout_draws.store(true, std::memory_order_relaxed);
    batch->unsettled.back().native_result = result;
    batch->native_export.reset();
    batch->native->current.store(false, std::memory_order_release);
    context.last_shared_write = target;
    pipeline_tail_ = result->completion();
    if (arm64_perf_detail && prepared)
        ++arm64_perf_detail->draw_deferred;
    return true;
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
    auto seed = target->seed();
    const auto generation = tracker->generation();
    if (!seed || !generation)
        return false;
    const bool full = area == HostRectangle { 0, 0, target->width, target->height };
    GlesRasterState raster;
    raster.color_mask = context.color_mask;
    raster.render_target_inverted_vertical = target->inverted_vertical;
    raster.scissor_enabled = !full;
    // clip_scissor returned host rows. EGL and its deferred ROI use GL rows.
    if (!target->inverted_vertical)
        area.y = static_cast<std::int32_t>(target->height - area.height) - area.y;
    raster.scissor_box = { area.x, area.y, static_cast<std::int32_t>(area.width),
        static_cast<std::int32_t>(area.height) };
    GlesProgramDraw draw;
    draw.clear_argb = context.color;
    if (planes.depth || planes.stencil)
        draw.clear_attachments = std::make_shared<GlesAttachmentClear>(planes);
    if (submit_scanout(group, context, thread, display, gate, target, draw, raster, 0))
        return true;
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
        if (batch && (batch->native || batch->superseded || batch->context != &context ||
                         !batch->matches_view(*target, gate))) {
            if ((!batch->sampled && !batch->swapped) || batch->gate == gate)
                return false;
            lock.unlock();
            if (preserve_sample(context, thread, display, batch))
                return true;
            if (!batch->native)
                return false;
            batch.reset();
        }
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

    if (!batch && stream.wait_for_room(*this, context, thread, group.worker.get(), draw))
        return true;
    const auto previous = batch ? batch->last_sequence.load() : 0;
    if (!baseline)
        baseline = std::make_shared<DisplayFrame>(DisplayFrame { target->width, target->height, 0, {} });
    std::size_t bytes {};
    std::shared_ptr<GlesProgramWorker::PreparedDraw> prepared;
    try {
        prepared = group.worker->prepare_cpu_draw(baseline, batch ? batch->storage->key : target->key,
            draw, 0, raster, thread, display.surface_store(), previous, &bytes);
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
        const bool replacing = batch && batch->worker_owner != group.worker;
        wait_for_program(thread, context, [batch, bytes, replacing] {
            if (batch) {
                const std::lock_guard lock(batch->ledger_mutex);
                batch->settle_locked();
                if ((batch->rollback_image || replacing) && !batch->unsettled.empty())
                    return false;
            }
            return draw_capacity(bytes);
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
    const auto wait_for_source = [&](LazySharedBatch::Pending tail) {
        if (arm64_perf_detail)
            ++arm64_perf_detail->draw_producer_waits;
        // A remote writer can append more draws as this issuer sleeps.
        // Retry against the latest generation once this exact tail retires.
        wait_for_program(thread, context, [tail] { return tail->ready(); });
        host_call_->blocked_on = std::move(tail);
        host_call_->retry_instruction = true;
    };
    bool feedback = false;
    bool synchronous_feedback = false;
    std::shared_ptr<LazySharedBatch> samples_own_batch;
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
        auto output = std::as_writable_bytes(std::span { elements });
        const auto& buffer = context.vao().elements;
        if (buffer ? !Arm64BufferView(buffer->bytes).copy_out(cpu.x[4], output)
                   : !cpu.x[4] || !memory.copy_out(cpu.x[4], output))
            return set_error(context, invalid_operation);
        thread_local Arm64VertexPacking packing;
        source_vertices = packing.decode(elements, index_size == 2, draw.indices);
    }
    const auto& layout = group.draw_layout(context.program, *program);
    std::bitset<programmable_texture_unit_count> rectangle_units;
    std::array<std::uint32_t, programmable_texture_unit_count> sampled_types {};
    for (const auto& uniform : layout.samplers) {
        const auto* assigned = program->uniform_at(uniform.location);
        for (std::size_t element = 0; element < uniform.size; ++element) {
            const auto unit = assigned && element < assigned->integers.size() ? assigned->integers[element] : 0;
            if (unit < 0 || static_cast<std::size_t>(unit) >= sampled_types.size())
                return set_error(context, invalid_operation);
            auto& type = sampled_types[static_cast<std::size_t>(unit)];
            if (type && type != uniform.type)
                return set_error(context, invalid_operation);
            type = uniform.type;
        }
    }
    auto* destination_gate = target->iosurface
        ? SurfaceStore::shared_page_publication_gate(*target->iosurface) : nullptr;
    for (std::size_t index = 0; index < sampled_types.size(); ++index) {
        if (!sampled_types[index])
            continue;
        if (sampled_types[index] == sampler_cube)
            return set_error(context, invalid_operation);
        rectangle_units[index] = sampled_types[index] == sampler_rect;
        const auto& texture = context.texture_units[index][rectangle_units[index] ? 1 : 0];
        // Texture zero and incomplete levels sample opaque black.
        if (!texture || !texture->storage || !texture->storage->has_color())
            continue;
        const auto& image = *texture->storage;
        if (rectangle_units[index])
            draw.rectangle_sizes[index] = { image.width, image.height };
        auto* source_gate = image.iosurface
            ? SurfaceStore::shared_page_publication_gate(*image.iosurface) : nullptr;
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
                    group.fd_targets) {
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
        if (image.deferred && !mipmapped && source_gate && source_gate != destination_gate &&
            (!target->iosurface || destination_gate) && texture->sampler.max_anisotropy == 1.0F) {
            // pending_for() intentionally denies leases during a swap. Retry
            // after its signal instead of turning that transient denial into
            // a blocking CPU read of the producer.
            if (wait_before_surface_write(context, thread, texture->storage))
                return;
            image.deferred->cpu_consumer.store(false, std::memory_order_relaxed);
            // Only full, allocated views retain this backing identity. It
            // survives process import and rebinding and excludes wrappers.
            const auto batch = std::dynamic_pointer_cast<LazySharedBatch>(image.deferred->producer.lock());
            if (batch && !batch->native && !batch->readback_completion && batch->gate == source_gate &&
                batch->inverted == image.inverted_vertical && !batch->published.load()) {
                auto& stream = lazy_shared_stream();
                std::unique_lock lock(stream.mutex);
                const auto& worker = batch->worker_owner;
                if (auto tail = batch->pending_tail(); !batch->superseded && tail) {
                    // Pending leases can be resolved on the same worker's
                    // FIFO across contexts. Admission revalidates the exact
                    // producer's gate, generation and command sequence.
                    if (worker == group.worker && !target->iosurface && layout.samplers.size() == 1 &&
                        batch->confirmed.load() && batch->healthy()) {
                        batch->sampled = true;
                        pending_source = batch;
                        draw.deferred_samples.push_back({ index, texture->sampler, {}, {},
                            GlesProgramDraw::DeferredSample::Pending { batch->storage->key,
                                std::move(tail), image.width, image.height, image.inverted_vertical } });
                        continue;
                    }
                    lock.unlock();
                    wait_for_source(std::move(tail));
                    return;
                }
                // sample_deferred checks executor and EGL share-group
                // compatibility and leases the producer's exact attachment.
                const auto sequence = batch->last_sequence.load();
                const auto valid = [&] {
                    return batch->last_sequence.load() == sequence &&
                        source_gate->pending_for(batch->owner()) && batch->generation_current();
                };
                if (!batch->superseded && batch->healthy() && batch->confirmed.load() && valid()) {
                    // lease_texture takes the EGL metadata mutex, which can be
                    // held during a driver call. Do not serialize other tasks'
                    // admissions or retirement behind that mutex.
                    lock.unlock();
                    if (group.worker->sample_deferred(draw, index, texture->sampler, *worker,
                            batch->storage->key, sequence, image.width, image.height, image.inverted_vertical)) {
                        lock.lock();
                        if (!batch->superseded && valid()) {
                            batch->last_used = ++stream.sequence;
                            batch->sampled = true;
                            if (worker == group.worker)
                                samples_own_batch = batch;
                            continue;
                        }
                        draw.deferred_samples.pop_back();
                    }
                }
            }
            // A lease exposes raw GL rows. If the view needs a flip, or
            // the two EGL contexts cannot share a lease, an FD publication
            // carries canonical rows and an immutable generation instead.
            if (batch && group.fd_targets && group.worker->shares_target_with(*batch->storage->renderer) &&
                batch->gate == source_gate && batch->storage->deferred == image.deferred &&
                batch->storage->width == image.width && batch->storage->height == image.height &&
                source_gate->pending_for(batch->owner()) && batch->generation_current()) {
                if (!batch->native && preserve_sample(context, thread, display, batch))
                    return;
                if (batch->native && !batch->native_export) {
                    auto reservation = source_gate->try_begin_draw(batch->owner(), [] { return false; });
                    if (reservation)
                        batch->export_native(display.surface_store());
                }
                const auto exported = batch->native_export;
                if (exported && !exported->ready()) {
                    wait_for_program(thread, context, [exported] { return exported->ready(); });
                    host_call_->blocked_on = exported;
                    host_call_->retry_instruction = true;
                    return;
                }
                if (exported && exported->surface_generation() && batch->settle_ready() && batch->healthy()) {
                    const auto sample = batch->native;
                    const auto versions = sample->surface->generations();
                    if (versions.gpu_newer() && versions.gpu == exported->surface_generation() &&
                        sample->surface->work_succeeded() && source_gate->pending_for(batch->owner()) &&
                        batch->generation_current()) {
                        draw.resident_samples.push_back({ index, sample->renderer, sample->surface,
                            texture->sampler, image.inverted_vertical, versions.gpu, sample });
                        continue;
                    }
                }
            }
        }
        if (!image.iosurface && (!mipmapped || (image.width == 1 && image.height == 1)) &&
            group.fd_targets && image.target->work_succeeded()) {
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
        if (source_gate && wait_for_image(context, thread, texture->storage))
            return;
        if (!refresh_sampled_texture(group, *texture))
            return record_gpu_failure(context);
        draw.textures[index] = texture->name;
        has_texture_upload = true;
    }
    const auto vertex_count = indexed ? static_cast<std::uint32_t>(source_vertices.size()) : count;
    std::uint64_t remaining = 64U * 1024U * 1024U;
    draw.attributes.reserve(std::min(layout.attributes.size(), context.vao().vertices.size()));
    for (const auto location : layout.attributes) {
        if (location >= context.vao().vertices.size())
            return set_error(context, invalid_operation);
        const auto& vertex = context.vao().vertices[location];
        // Current attribute values belong to the context, independent of the VAO.
        auto& attribute = draw.attributes.emplace_back();
        attribute.location = location;
        attribute.value = context.constants[location];
        if (vertex.enabled) {
            const auto stride = vertex.size * vertex_component_size(vertex.type);
            const auto size = std::uint64_t { vertex_count } * stride;
            if ((!vertex.buffer && !vertex.address) || !stride || size > remaining)
                return set_error(context, invalid_operation);
            remaining -= size;
            attribute.size = vertex.size;
            attribute.type = vertex.type;
            attribute.normalized = vertex.normalized;
            attribute.stride = stride;
            const auto bytes = draw.append_attribute(attribute, static_cast<std::size_t>(size));
            const auto pack = [&](const auto& source) {
                return copy_arm64_vertices(source, vertex.address, vertex.stride ? vertex.stride : stride,
                    first, source_vertices, stride, bytes);
            };
            if (vertex.buffer ? !pack(Arm64BufferView(vertex.buffer->bytes)) : !pack(memory))
                return set_error(context, invalid_operation);
        }
    }
    auto raster = context.raster;
    if (!context.polygon_offset)
        raster.polygon_factor = raster.polygon_units = 0;
    const auto& fb = context.framebuffers.at(context.framebuffer);
    raster.depth.write = context.depth_mask;
    raster.depth.test &= bool(fb.depth);
    raster.stencil_test &= bool(fb.stencil);
    raster.stencil_writemask_front = context.stencil_front_mask;
    raster.stencil_writemask_back = context.stencil_back_mask;
    if (fb.depth) {
        raster.depth.attachment = fb.depth->storage;
        raster.depth.clears = fb.depth->depth_clears;
        if (raster.depth.clears && !raster.depth.clears->empty())
            draw.depth_generation = raster.depth.clears->back().generation;
    }
    if (fb.stencil) {
        raster.stencil_identity = fb.stencil->storage;
        raster.stencil_clears = fb.stencil->stencil_clears;
        if (raster.stencil_clears && !raster.stencil_clears->empty())
            raster.stencil_generation = raster.stencil_clears->back().generation;
    }
    if (context.active_query)
        draw.samples_passed = context.queries.at(context.active_query).passed;
    draw.stencil_attachment = bool(fb.stencil);
    draw.depth_test = raster.depth.test;
    draw.depth_write = context.depth_mask;
    draw.depth_function = raster.depth.function;
    draw.depth_clear = context.clear_depth;
    static_cast<GlesFragmentState&>(draw) = raster;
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
    const auto track_samples = [&context, rectangle_units](const GlesProgramDraw& packet,
                                   const std::shared_ptr<const GlesWorkCompletion>& completion) {
        for (const auto& sample : packet.resident_samples)
            context.texture_units[sample.unit][rectangle_units[sample.unit] ? 1 : 0]->storage->last_sample = completion;
    };
    if (destination_gate && !synchronous_feedback &&
        submit_scanout(group, context, thread, display, destination_gate, target, draw, raster, mode)) {
        if (!host_call_)
            track_samples(draw, pipeline_tail_->lock());
        return;
    }
    // A private GL attachment has no guest-visible page backing. Keep its
    // authoritative contents on the renderer until a CPU consumer requests it.
    // Private CPU-only renderers can use the same single FIFO transaction
    // as a failed native capture, including pre-draw attachment snapshots.
    const bool private_fifo = !target->iosurface && !synchronous_feedback && draw.color_outputs.empty();
    const bool native_target = private_fifo || (!target->iosurface && group.shared_targets);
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
    auto* gate = destination_gate;
    using DeferredStatus = GlesDeferredDrawStatus;
    using Receipt = LazyDrawReceipt;
    // A captured lease survives retiring its original key. Free the slot
    // for an independent IOSurface output while retaining that exact input.
    if (gate && samples_own_batch && target->deferred) {
        if (preserve_sample(context, thread, display, samples_own_batch))
            return;
        if (samples_own_batch->native)
            samples_own_batch.reset();
    }
    auto seed = gate && !samples_own_batch && group.worker->supports_deferred_cpu_draws()
        ? target->seed()
        : nullptr;
    // The CPU baseline is needed only at the beginning of a batch. Acquiring a
    // pixel snapshot on each draw would itself observe the previous draw.
    bool lazy_healthy = false;
    std::shared_ptr<LazySharedBatch> previous_target;
    if (seed) {
        auto& shared_draw = lazy_shared_stream();
        std::shared_ptr<LazySharedBatch> current;
        {
            const std::lock_guard lock(shared_draw.mutex);
            current = shared_draw.current(group.worker.get());
            if (current && (current->native || current->superseded || current->context != &context ||
                               !current->matches_view(*target, gate))) {
                previous_target = std::move(current);
            }
        }
        // Retire a settled rejection before capturing a fresh first image.
        // No dependent draw should inherit a rejected sequence as a version.
        if (current && current->readback_completion && wait_for_publication(context, thread, current))
            return;
        lazy_healthy = current && current->healthy();
        if (current && !current->published.load(std::memory_order_acquire) &&
            (lazy_healthy || !current->settle_ready())) {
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
        if (previous_target && (previous_target->sampled || previous_target->swapped) &&
            previous_target->gate != gate) {
            if (preserve_sample(context, thread, display, previous_target))
                return;
            if (previous_target->native)
                previous_target.reset();
        }
        if (previous_target && wait_for_publication(context, thread, previous_target))
            return;
        if (target->deferred && wait_for_image(context, thread, target))
            return;
        if (seed && lazy_shared_stream().wait_for_room(*this, context, thread, group.worker.get(), draw))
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
    std::shared_ptr<GlesProgramWorker::PreparedDraw> initial_prepared;
    // A full CPU image can bootstrap a compatible attachment. A version-only
    // hint may have been evicted and must retain its synchronous rejection retry.
    const bool compatible_input = lazy_batch
        ? lazy_previous && (lazy_batch->confirmed.load(std::memory_order_acquire) ||
              !lazy_batch->shader_bootstrap || !lazy_baseline->pixels.empty()) &&
            lazy_healthy && lazy_batch->inverted == target->inverted_vertical &&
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
        auto prepared = group.worker->prepare_cpu_draw(lazy_baseline,
            lazy_batch ? lazy_batch->storage->key : target->key, draw, mode,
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
        wait_for_source(draw.deferred_samples.front().pending->completion);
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
                        lazy_batch ? lazy_batch->storage->key : target->key,
                        draw, mode, raster, thread, display.surface_store(),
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
