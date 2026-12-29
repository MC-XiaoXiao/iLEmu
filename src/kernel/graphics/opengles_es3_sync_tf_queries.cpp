// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/opengles_hle.hpp"

#include <algorithm>
#include <chrono>
#include <initializer_list>
#include <new>

namespace ilemu {
namespace {
    namespace gl = gles_abi;
    constexpr std::uint32_t samples = 0x8c2fU;
    constexpr std::uint32_t conservative_samples = 0x8d6aU;
    constexpr std::uint32_t primitives_written = 0x8c88U;
    constexpr std::uint32_t time_elapsed = 0x88bfU;
    constexpr std::uint32_t sync_complete = 0x9117U;
    constexpr std::uint32_t already_signaled = 0x911aU;
    constexpr std::uint32_t timeout_expired = 0x911bU;
    constexpr std::uint32_t condition_satisfied = 0x911cU;
    constexpr std::uint32_t wait_failed = 0x911dU;
    constexpr std::uint32_t fence_apple = 0x8a0bU;

    bool query_target(UserlandHleCall& call)
    {
        const auto target = call.argument(0);
        return target == samples || target == conservative_samples ||
               target == primitives_written ||
               (target == time_elapsed && call.symbol().ends_with("EXT"));
    }

    std::uint64_t monotonic_ns()
    {
        using namespace std::chrono;
        return static_cast<std::uint64_t>(
            duration_cast<nanoseconds>(steady_clock::now().time_since_epoch())
                .count());
    }

    bool valid_names(UserlandHleCall& call, std::uint32_t count,
        std::uint32_t address, MemoryPermission permission)
    {
        return !count ||
               (address && count <= UINT32_MAX / 4U &&
                   call.memory().accessible(address, count * 4U, permission));
    }

    // Darwin ARMv7 packs the timeout immediately after flags. argument()
    // already accounts for the context prefix on a GLI entry.
    std::uint64_t wait_timeout(UserlandHleCall& call)
    {
        const std::uint64_t timeout =
            static_cast<std::uint64_t>(call.argument(2)) |
            (static_cast<std::uint64_t>(call.argument(3)) << 32);
        return timeout;
    }
}

void OpenGlesHle::record_draw_queries(ContextState& context, std::uint32_t mode,
    std::uint32_t count, std::uint32_t instance_count)
{
    for (const auto& [target, id] : context.active_queries) {
        if (!id) // Deleted while active. EndQuery still closes this target.
            continue;
        auto& result = context.queries.at(id).result;
        if (target == samples || target == conservative_samples) {
            if (!context.enabled_capabilities.contains(gl::rasterizer_discard) &&
                (!context.enabled_capabilities.contains(gl::scissor_test) ||
                    (context.scissor_box[2] && context.scissor_box[3])))
                result = 1;
        } else if (target == primitives_written &&
                   context.feedback().capturing()) {
            const auto vertices = mode == gl::triangles ? 3U
                                  : mode == gl::lines   ? 2U
                                                        : 1U;
            result += (count / vertices) * instance_count;
        }
    }
}

std::shared_ptr<OpenGlesHle::GpuTimeline::Fence>
OpenGlesHle::GpuTimeline::covering(std::uint64_t sequence) const
{
    for (const auto& fence : fences)
        if (sequence <= fence->sequence)
            return fence;
    return { };
}

bool OpenGlesHle::GpuTimeline::signaled(std::uint64_t sequence)
{
    if (completion && completion->ready()) {
        if (completion->succeeded())
            finished = std::max(finished, polling);
        completion.reset();
    }
    // A FIFO ticket only publishes the probe. The Vulkan submission itself
    // must also have signaled before advancing the guest timeline.
    while (!fences.empty()) {
        const auto& fence = *fences.front();
        if (fence.sequence > finished) {
            if (!fence.issued->ready())
                break;
            if (fence.issued->succeeded()) {
                if (fence.probe && !fence.probe(false))
                    break;
                finished = fence.sequence;
            }
        }
        fences.pop_front();
    }
    return sequence <= finished;
}

bool OpenGlesHle::has_pending_program_target_through(std::uint64_t sequence) const
{
    return std::ranges::any_of(pending_program_targets_, [sequence](const auto& item) {
        const auto first = item.second.first_submission;
        return first == 0 || first <= sequence;
    });
}

void OpenGlesHle::insert_gpu_fence()
{
    if (gpu_.signaled(gpu_.submitted) || has_pending_program_target_through(gpu_.submitted) ||
        gpu_.covering(gpu_.submitted))
        return;
    // Bound retained submissions even if the driver stops making progress.
    // Fall back to the existing FIFO finish when under pressure.
    if (gpu_.fences.size() >= 16) {
        static_cast<void>(poll_gpu(gpu_.submitted, true));
        return;
    }
    auto fence = std::make_shared<GpuTimeline::Fence>();
    fence->sequence = gpu_.submitted;
    fence->renderer = renderer_;
    const auto result = enqueue_gles_host_work(0,
        [fence, lifetime = renderer_lifetime_, key = gpu_.target](DisplayFrame&) {
            return fence->renderer->insert_fence(key, fence->probe);
        });
    if (result) {
        fence->issued = result->completion();
        gpu_.fences.push_back(std::move(fence));
    }
}

bool OpenGlesHle::poll_gpu(std::uint64_t sequence, bool wait)
{
    if (gpu_.signaled(sequence))
        return true;
    if ((gpu_.completion && sequence <= gpu_.polling) || has_pending_program_target_through(sequence))
        return false;
    const auto fence = gpu_.covering(sequence);
    if (fence && !wait)
        return false;
    const auto result = enqueue_gles_host_work(
        0, [renderer = renderer_, lifetime = renderer_lifetime_,
               key = gpu_.target, fence](DisplayFrame&) {
            if (fence)
                return fence->issued->succeeded() &&
                       (!fence->probe || fence->probe(true));
            // The newest target may still be resident only on the program
            // worker. Capture the queue even if Vulkan has no such target.
            GlesRenderer::FenceProbe probe;
            return renderer->insert_fence(key, probe) && (!probe || probe(true));
        });
    if (!result)
        return false;
    // A fallback finish cannot certify later, still-resident program draws.
    gpu_.polling = fence ? fence->sequence : sequence;
    gpu_.completion = result->completion();
    return gpu_.signaled(sequence);
}

void OpenGlesHle::await_gpu(UserlandHleCall& call, std::uint64_t sequence,
    UserlandHleRegistry::Handler completed)
{
    if (program_flush_failed_)
        return;
    if (gpu_.signaled(sequence) ||
        (gpu_.covering(sequence) && poll_gpu(sequence, true)))
        return completed(call);
    // Reuse a pending finish when it covers this fence. Keep only immutable
    // completion data across the wait, so deleting the name cannot invalidate
    // it.
    const bool reuse = gpu_.completion && sequence <= gpu_.polling;
    auto finish = [this, through = reuse ? gpu_.polling : sequence,
                      owner = renderer_owner_,
                      completed = std::move(completed)](
                      UserlandHleCall& resumed, bool ok) {
        if (!ok || owner != renderer_owner_)
            return set_gl_error(resumed, gl::invalid_operation);
        gpu_.finished = std::max(gpu_.finished, through);
        completed(resumed);
    };
    if (reuse) {
        const auto ticket = gpu_.completion;
        call.suspend_for_host([ticket] { return ticket->ready(); },
            [ticket, finish](UserlandHleCall& resumed) {
                finish(resumed, ticket->succeeded());
            },
            ticket->ticket());
        return;
    }
    // The call gate has published all program targets through this sequence.
    // Wait on the shared queue even if another context issued the fence.
    submit_renderer_async(
        call, gpu_.target, true, renderer_lifetime_, std::move(finish));
}

void OpenGlesHle::register_es3_sync_tf_queries(UserlandHleRegistry& registry)
{
    using Context = ContextState;
    const auto add = [this, &registry](
                         std::initializer_list<const char*> symbols,
                         auto handler, std::uint32_t failure = 0) {
        for (const auto* symbol : symbols)
            registry.register_function("/OpenGLES.framework/OpenGLES", symbol,
                [this, handler, failure](UserlandHleCall& call) {
                    auto* context = current_context(call);
                    if (!context) {
                        call.set_return(failure);
                        return set_gl_error(call, gl::invalid_operation);
                    }
                    try {
                        handler(call, *context);
                    } catch (const std::bad_alloc&) {
                        call.set_return(failure);
                        set_gl_error(call, gl::out_of_memory);
                    }
                });
    };

    const auto generate = [this](auto objects, auto next) {
        return [this, objects, next](UserlandHleCall& call, Context& context) {
            const auto count = call.argument(0), address = call.argument(1);
            if (!valid_names(call, count, address, MemoryPermission::Write))
                return set_gl_error(call, gl::invalid_value);
            auto& names = context.*objects;
            auto& name = context.*next;
            for (std::uint32_t i = 0; i < count; ++i) {
                while (!name || names.contains(name))
                    ++name;
                names.try_emplace(name);
                if (!call.memory().write32(address + 4U * i, name)) {
                    names.erase(name);
                    return set_gl_error(call, gl::invalid_value);
                }
                ++name;
            }
        };
    };
    const auto remove = [this](auto erase) {
        return [this, erase](UserlandHleCall& call, Context& context) {
            const auto count = call.argument(0), address = call.argument(1);
            if (!valid_names(call, count, address, MemoryPermission::Read))
                return set_gl_error(call, gl::invalid_value);
            for (std::uint32_t i = 0; i < count; ++i) {
                const auto id = call.memory().read32(address + 4U * i);
                if (!id)
                    return set_gl_error(call, gl::invalid_value);
                if (*id)
                    erase(call, context, *id);
            }
        };
    };

    add({ "_glGenTransformFeedbacks" },
        generate(&Context::feedback_objects, &Context::next_feedback));
    add({ "_glDeleteTransformFeedbacks" },
        remove(
            [this](UserlandHleCall& call, Context& context, std::uint32_t id) {
                const auto it = context.feedback_objects.find(id);
                if (it == context.feedback_objects.end())
                    return;
                if (it->second && it->second->active)
                    return set_gl_error(call, gl::invalid_operation);
                if (context.bound_feedback == id)
                    context.bound_feedback = 0;
                context.feedback_objects.erase(it);
                context.object_labels.erase({ gl::transform_feedback, id });
            }));
    add({ "_glBindTransformFeedback" },
        [this](UserlandHleCall& call, Context& context) {
            if (call.argument(0) != gl::transform_feedback)
                return set_gl_error(call, gl::invalid_enum);
            if (context.feedback().capturing())
                return set_gl_error(call, gl::invalid_operation);
            const auto id = call.argument(1);
            if (id) {
                const auto it = context.feedback_objects.find(id);
                if (it == context.feedback_objects.end())
                    return set_gl_error(call, gl::invalid_operation);
                if (!it->second)
                    it->second.emplace();
            }
            context.bound_feedback = id;
        });
    add({ "_glIsTransformFeedback" },
        [](UserlandHleCall& call, Context& context) {
            const auto it = context.feedback_objects.find(call.argument(0));
            call.set_return(it != context.feedback_objects.end() && it->second);
        });
    add({ "_glBeginTransformFeedback" }, [this](UserlandHleCall& call,
                                             Context& context) {
        const auto mode = call.argument(0);
        if (mode != gl::points && mode != gl::lines && mode != gl::triangles)
            return set_gl_error(call, gl::invalid_enum);
        auto& feedback = context.feedback();
        const auto* program = programs_.program(context.current_program);
        if (feedback.active || !program || !program->linked ||
            program->feedback_varyings.empty())
            return set_gl_error(call, gl::invalid_operation);
        const auto count = program->feedback_mode == gl::interleaved_attribs
                               ? 1U
                               : program->feedback_varyings.size();
        for (std::size_t i = 0; i < count; ++i) {
            const auto* buffer = resources_.buffer(feedback.buffers[i].buffer);
            if (!buffer || buffer->mapped_address)
                return set_gl_error(call, gl::invalid_operation);
        }
        feedback.active = true;
        feedback.mode = mode;
        feedback.program = context.current_program;
    });
    add({ "_glEndTransformFeedback" },
        [this](UserlandHleCall& call, Context& context) {
            auto& feedback = context.feedback();
            if (!feedback.active)
                return set_gl_error(call, gl::invalid_operation);
            feedback.active = feedback.paused = false;
            feedback.program = 0;
        });
    add({ "_glPauseTransformFeedback" },
        [this](UserlandHleCall& call, Context& context) {
            auto& feedback = context.feedback();
            if (!feedback.capturing())
                return set_gl_error(call, gl::invalid_operation);
            feedback.paused = true;
        });
    add({ "_glResumeTransformFeedback" },
        [this](UserlandHleCall& call, Context& context) {
            auto& feedback = context.feedback();
            if (!feedback.active || !feedback.paused ||
                context.current_program != feedback.program)
                return set_gl_error(call, gl::invalid_operation);
            feedback.paused = false;
        });
    const auto lookup_program = [this](UserlandHleCall& call) {
        const auto name = call.argument(0);
        auto* program = programs_.program(name);
        if (!program)
            set_gl_error(call, programs_.is_shader(name) ? gl::invalid_operation
                                                         : gl::invalid_value);
        return program;
    };
    add({ "_glTransformFeedbackVaryings" },
        [this, lookup_program](UserlandHleCall& call, Context&) {
            auto* program = lookup_program(call);
            if (!program)
                return;
            const auto count = call.argument(1), names = call.argument(2),
                       mode = call.argument(3);
            if (mode != gl::interleaved_attribs && mode != gl::separate_attribs)
                return set_gl_error(call, gl::invalid_enum);
            if ((mode == gl::separate_attribs && count > gl::feedback_bindings) ||
                count > gl::maximum_shader_source_bytes ||
                !valid_names(call, count, names, MemoryPermission::Read))
                return set_gl_error(call, gl::invalid_value);
            std::vector<std::string> pending;
            auto remaining = gl::maximum_shader_source_bytes;
            for (std::uint32_t i = 0; i < count; ++i) {
                const auto address = call.memory().read32(names + 4U * i);
                if (!address || !*address)
                    return set_gl_error(call, gl::invalid_value);
                auto name = call.memory().read_c_string(*address, remaining);
                if (!name || name->size() >= remaining)
                    return set_gl_error(call, gl::invalid_value);
                remaining -= name->size() + 1U;
                pending.push_back(std::move(*name));
            }
            program->pending_feedback_varyings = std::move(pending);
            program->pending_feedback_mode = mode;
        });
    add({ "_glGetTransformFeedbackVarying" },
        [this, lookup_program](UserlandHleCall& call, Context&) {
            if (const auto* program = lookup_program(call))
                write_active_variable(call, program->feedback_varyings);
        });

    add({ "_glGenQueries", "_glGenQueriesEXT" },
        generate(&Context::queries, &Context::next_query));
    add({ "_glDeleteQueries", "_glDeleteQueriesEXT" },
        remove([](UserlandHleCall&, Context& context, std::uint32_t id) {
            const auto it = context.queries.find(id);
            if (it == context.queries.end())
                return;
            const auto current = context.active_queries.find(it->second.target);
            if (current != context.active_queries.end() &&
                current->second == id)
                current->second = 0;
            context.queries.erase(it);
            context.object_labels.erase({ 0x9153U, id });
        }));
    add({ "_glIsQuery", "_glIsQueryEXT" },
        [](UserlandHleCall& call, Context& context) {
            const auto it = context.queries.find(call.argument(0));
            call.set_return(it != context.queries.end() && it->second.target);
        });
    add({ "_glBeginQuery", "_glBeginQueryEXT" },
        [this](UserlandHleCall& call, Context& context) {
            if (!query_target(call))
                return set_gl_error(call, gl::invalid_enum);
            const auto target = call.argument(0), id = call.argument(1);
            const auto it = context.queries.find(id);
            if (it == context.queries.end() ||
                context.active_queries.contains(target) ||
                (target == samples &&
                    context.active_queries.contains(conservative_samples)) ||
                (target == conservative_samples &&
                    context.active_queries.contains(samples)) ||
                (it->second.target && it->second.target != target))
                return set_gl_error(call, gl::invalid_operation);
            context.active_queries.emplace(target, id);
            it->second = { target, 0, 0,
                target == time_elapsed ? monotonic_ns() : 0 };
        });
    add({ "_glEndQuery", "_glEndQueryEXT" }, [this](UserlandHleCall& call,
                                                 Context& context) {
        if (!query_target(call))
            return set_gl_error(call, gl::invalid_enum);
        const auto it = context.active_queries.find(call.argument(0));
        if (it == context.active_queries.end())
            return set_gl_error(call, gl::invalid_operation);
        if (!it->second) {
            context.active_queries.erase(it);
            return;
        }
        auto& query = context.queries.at(it->second);
        query.sequence = gpu_.submitted;
        if (query.target == time_elapsed)
            query.result = static_cast<std::uint32_t>(std::min<std::uint64_t>(
                UINT32_MAX, monotonic_ns() - query.start_ns));
        context.active_queries.erase(it);
    });
    add({ "_glGetQueryiv", "_glGetQueryivEXT" }, [this](UserlandHleCall& call,
                                                     Context& context) {
        if (!query_target(call))
            return set_gl_error(call, gl::invalid_enum);
        const auto target = call.argument(0);
        std::uint32_t value = 0;
        switch (call.argument(1)) {
        case 0x8865U: // CURRENT_QUERY
            if (const auto it = context.active_queries.find(target);
                it != context.active_queries.end())
                value = it->second;
            break;
        case 0x8864U: // QUERY_COUNTER_BITS_EXT
            value =
                target == samples || target == conservative_samples ? 1U : 32U;
            break;
        default:
            return set_gl_error(call, gl::invalid_enum);
        }
        if (!call.argument(2) ||
            !call.memory().write32(call.argument(2), value))
            set_gl_error(call, gl::invalid_value);
    });
    add({ "_glGetQueryObjectuiv", "_glGetQueryObjectuivEXT",
            "_glGetQueryObjectivEXT" },
        [this](UserlandHleCall& call, Context& context) {
            const auto id = call.argument(0);
            const auto it = context.queries.find(id);
            if (it == context.queries.end() || !it->second.target)
                return set_gl_error(call, gl::invalid_operation);
            const auto active = context.active_queries.find(it->second.target);
            if (active != context.active_queries.end() && active->second == id)
                return set_gl_error(call, gl::invalid_operation);
            const auto pname = call.argument(1), output = call.argument(2);
            if (pname != 0x8866U && pname != 0x8867U)
                return set_gl_error(call, gl::invalid_enum);
            if (pname == 0x8867U) { // QUERY_RESULT_AVAILABLE
                if (!output || !call.memory().write32(
                                   output, poll_gpu(it->second.sequence)))
                    set_gl_error(call, gl::invalid_value);
                return;
            }
            auto value = it->second.result;
            if (call.symbol().ends_with("ObjectivEXT"))
                value = std::min(value, static_cast<std::uint32_t>(INT32_MAX));
            await_gpu(call, it->second.sequence,
                [this, output, value](UserlandHleCall& resumed) {
                    if (!output || !resumed.memory().write32(output, value))
                        set_gl_error(resumed, gl::invalid_value);
                });
        });

    add({ "_glFenceSync", "_glFenceSyncAPPLE" },
        [this](UserlandHleCall& call, Context& context) {
            const auto condition = call.argument(0), flags = call.argument(1);
            call.set_return(0);
            if (condition != sync_complete)
                return set_gl_error(call, gl::invalid_enum);
            if (flags)
                return set_gl_error(call, gl::invalid_value);
            if (!next_sync_)
                return set_gl_error(call, gl::out_of_memory);
            insert_gpu_fence();
            context.sharegroup->syncs.emplace(next_sync_, gpu_.submitted);
            call.set_return(next_sync_++);
        });
    add({ "_glIsSync", "_glIsSyncAPPLE" }, [](UserlandHleCall& call,
                                               Context& context) {
        call.set_return(context.sharegroup->syncs.contains(call.argument(0)));
    });
    add({ "_glDeleteSync", "_glDeleteSyncAPPLE" },
        [this](UserlandHleCall& call, Context& context) {
            const auto sync = call.argument(0);
            if (sync && !context.sharegroup->syncs.erase(sync))
                set_gl_error(call, gl::invalid_value);
        });
    add(
        { "_glClientWaitSync", "_glClientWaitSyncAPPLE" },
        [this](UserlandHleCall& call, Context& context) {
            const auto it = context.sharegroup->syncs.find(call.argument(0));
            const auto flags = call.argument(1);
            const auto timeout = wait_timeout(call);
            call.set_return(wait_failed);
            if (it == context.sharegroup->syncs.end() || (flags & ~1U))
                return set_gl_error(call, gl::invalid_value);
            if (program_flush_failed_)
                return;
            if (gpu_.signaled(it->second))
                return call.set_return(already_signaled);
            if (!timeout)
                return call.set_return(
                    poll_gpu(it->second) ? already_signaled : timeout_expired);
            if (timeout != UINT64_MAX) {
                // Queue admission and execution share one deadline. Never
                // fall through to an unbounded finish when the FIFO is full.
                const auto expired = [start = monotonic_ns(), timeout] {
                    return monotonic_ns() - start >= timeout;
                };
                const auto wait = [this, expired, sequence = it->second,
                                      owner = renderer_owner_](
                                      auto retry, UserlandHleCall& waiting) -> void {
                    if (owner != renderer_owner_)
                        return set_gl_error(waiting, gl::invalid_operation);
                    if (poll_gpu(sequence, true))
                        return waiting.set_return(condition_satisfied);
                    if (!gpu_.completion || sequence > gpu_.polling) {
                        waiting.suspend_for_host(
                            [expired] {
                                return expired() || gles_host_work_capacity(0);
                            },
                            [retry, expired](UserlandHleCall& resumed) {
                                if (expired())
                                    return resumed.set_return(timeout_expired);
                                retry(retry, resumed);
                            });
                        return;
                    }
                    // Keep the finish in flight even if this waiter expires.
                    const auto ticket = gpu_.completion;
                    waiting.suspend_for_host(
                        [ticket, expired] { return ticket->ready() || expired(); },
                        [this, ticket, owner,
                            through = gpu_.polling](UserlandHleCall& resumed) {
                            if (!ticket->ready())
                                return resumed.set_return(timeout_expired);
                            if (owner != renderer_owner_ || !ticket->succeeded())
                                return set_gl_error(
                                    resumed, gl::invalid_operation);
                            gpu_.finished = std::max(gpu_.finished, through);
                            resumed.set_return(condition_satisfied);
                        });
                };
                return wait(wait, call);
            }
            await_gpu(call, it->second, [](UserlandHleCall& resumed) {
                resumed.set_return(condition_satisfied);
            });
        },
        wait_failed);
    const auto finished = [](UserlandHleCall&) { };
    add({ "_glWaitSync", "_glWaitSyncAPPLE" },
        [this, finished](UserlandHleCall& call, Context& context) {
            const auto it = context.sharegroup->syncs.find(call.argument(0));
            if (it == context.sharegroup->syncs.end() || call.argument(1) ||
                wait_timeout(call) != UINT64_MAX)
                return set_gl_error(call, gl::invalid_value);
            await_gpu(call, it->second, finished);
        });
    add({ "_glGetSynciv", "_glGetSyncivAPPLE" }, [this](UserlandHleCall& call,
                                                     Context& context) {
        const auto it = context.sharegroup->syncs.find(call.argument(0));
        const auto capacity = static_cast<std::int32_t>(call.argument(2));
        if (it == context.sharegroup->syncs.end() || capacity < 0)
            return set_gl_error(call, gl::invalid_value);
        std::uint32_t value = 0;
        switch (call.argument(1)) {
        case 0x9112U:
            value = 0x9116U;
            break; // OBJECT_TYPE = SYNC_FENCE
        case 0x9113U:
            value = sync_complete;
            break; // SYNC_CONDITION
        case 0x9114U:
            value = poll_gpu(it->second) ? 0x9119U : 0x9118U;
            break;
        case 0x9115U:
            break; // SYNC_FLAGS
        default:
            return set_gl_error(call, gl::invalid_enum);
        }
        const auto length = call.argument(3), output = call.argument(4);
        if ((capacity && (!output || !call.memory().write32(output, value))) ||
            (length && !call.memory().write32(length, capacity ? 1U : 0U)))
            set_gl_error(call, gl::invalid_value);
    });

    add({ "_glGenFencesAPPLE" },
        generate(&Context::fences, &Context::next_fence));
    add({ "_glDeleteFencesAPPLE" },
        remove([](UserlandHleCall&, Context& context, std::uint32_t id) {
            context.fences.erase(id);
        }));
    add({ "_glSetFenceAPPLE" },
        [this](UserlandHleCall& call, Context& context) {
            const auto id = call.argument(0);
            if (!id)
                return set_gl_error(call, gl::invalid_operation);
            insert_gpu_fence();
            context.fences[id] = gpu_.submitted;
        });
    add({ "_glIsFenceAPPLE" }, [](UserlandHleCall& call, Context& context) {
        const auto it = context.fences.find(call.argument(0));
        call.set_return(it != context.fences.end() && it->second.has_value());
    });
    const auto object = [this, finished](bool fence, bool test) {
        return [this, finished, fence, test](
                   UserlandHleCall& call, Context& context) {
            const auto type = fence ? fence_apple : call.argument(0);
            const auto name = call.argument(fence ? 0U : 1U);
            if (test)
                call.set_return(1);
            auto sequence = gpu_.submitted;
            bool exists = false;
            switch (type) {
            case 0x8a0aU: // DRAW_PIXELS_APPLE
                exists = true;
                break;
            case fence_apple: {
                const auto it = context.fences.find(name);
                exists = it != context.fences.end();
                // A reserved, unset name behaves as an already finished fence.
                if (exists)
                    sequence = it->second.value_or(0);
                break;
            }
            case 0x1702U: { // TEXTURE
                const auto it = texture_names_.find(name);
                exists = !name || (it != texture_names_.end() &&
                                      resources_.has_texture(it->second));
                break;
            }
            case gl::vertex_array: {
                const auto it = context.vertex_array_objects.find(name);
                exists = !name || (it != context.vertex_array_objects.end() &&
                                      it->second.has_value());
                break;
            }
            case 0x85b3U: // BUFFER_OBJECT_APPLE
                exists = resources_.has_buffer(name);
                break;
            case gl::framebuffer:
                exists = context.framebuffers.contains(name) &&
                         context.framebuffers.at(name).created;
                break;
            case gl::renderbuffer:
                exists = context.sharegroup->renderbuffers.contains(name) &&
                         context.sharegroup->renderbuffers.at(name).created;
                break;
            default:
                return set_gl_error(call, gl::invalid_operation);
            }
            if (!exists)
                return set_gl_error(call, gl::invalid_operation);
            if (test)
                call.set_return(poll_gpu(sequence));
            else
                await_gpu(call, sequence, finished);
        };
    };
    add({ "_glTestFenceAPPLE" }, object(true, true), 1U);
    add({ "_glFinishFenceAPPLE" }, object(true, false));
    add({ "_glTestObjectAPPLE" }, object(false, true), 1U);
    add({ "_glFinishObjectAPPLE" }, object(false, false));
}

} // namespace ilemu
