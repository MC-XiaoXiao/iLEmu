// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "foundation/address_space.hpp"
#include "foundation/cpu.hpp"
#include "foundation/output.hpp"
#include "kernel/opengles_hle.hpp"

#include <limits>
#include <new>
#include <stdexcept>
#include <utility>

namespace ilemu {

std::shared_ptr<OpenGlesHle::SyncLease> OpenGlesHle::program_wait(
    UserlandHleCall& call)
{
    if (sync_lease_ && !sync_lease_->consumed) {
        if (sync_lease_->owner != draw_issuer(call))
            throw std::logic_error { "graphics wait bypassed its owner gate" };
        return sync_lease_;
    }
    auto lease = std::make_shared<SyncLease>();
    lease->owner = draw_issuer(call);
    sync_lease_ = lease;
    return lease;
}

void OpenGlesHle::park_program_job(UserlandHleCall& call,
    std::shared_ptr<SyncLease> lease, UserlandHleRegistry::Handler completion)
{
    const auto result = lease->result;
    call.suspend_for_host([result] { return result->ready(); },
        [this, lease, completion = std::move(completion)](
            UserlandHleCall& resumed) {
            try {
                lease->consume();
            } catch (const std::bad_alloc&) {
                set_gl_error(resumed, gles_abi::out_of_memory);
                return;
            } catch (...) {
                set_gl_error(resumed, gles_abi::invalid_operation);
                return;
            }
            completion(resumed);
        },
        result->ticket());
}

void OpenGlesHle::with_program_renderer(
    UserlandHleCall& call, ProgramCompletion completion)
{
    if (program_renderer_ && program_renderer_->initialized()) {
        completion(call, true);
        return;
    }
    const auto lease = program_wait(call);
    std::shared_ptr<GlesValueResult<GlesProgramWorker::Initialization>> result;
    try {
        program_renderer_ = GlesProgramWorker::begin_create(result);
    } catch (const std::exception& failure) {
        program_renderer_error_ = failure.what();
        lease->consume();
        completion(call, false);
        return;
    }
    if (!result) {
        call.suspend_for_host(
            [] {
                return gles_host_work_capacity(
                    GlesProgramWorker::initialization_bytes);
            },
            [this, completion = std::move(completion)](
                UserlandHleCall& resumed) {
                with_program_renderer(resumed, completion);
            });
        return;
    }
    lease->result = result->completion;
    lease->complete_core = [this, result, owner = renderer_owner_] {
        if (owner != renderer_owner_)
            return;
        if (result->completion->succeeded()) {
            program_renderer_->complete_initialization(
                std::move(result->value));
            program_renderer_error_.clear();
        } else {
            program_renderer_error_ = result->value.error.empty()
                                          ? "cannot initialize GLES executor"
                                          : std::move(result->value.error);
            // Retirement is a worker request, including on failed creation.
            program_renderer_.reset();
        }
    };
    park_program_job(call, lease,
        [this, completion = std::move(completion)](UserlandHleCall& resumed) {
            const auto ready =
                program_renderer_ && program_renderer_->initialized();
            if (ready) {
                const auto sharing = !program_renderer_->shares_target_with(*renderer_) ? "cpu"
                    : renderer_->program_target_api() == GlesProgramTarget::Api::ExternalMemoryFd
                        ? "external-memory-fd" : "ahb";
                resumed.output().marker("[gles] GLSL executor=" +
                    std::string { program_renderer_->name() } + " target-sharing=" + sharing);
            }
            completion(resumed, ready);
        });
}

void OpenGlesHle::with_program_limits(
    UserlandHleCall& call, ProgramCompletion completion)
{
    if (program_limits_) {
        completion(call, true);
        return;
    }
    with_program_renderer(call, [this, completion = std::move(completion)](
                                    UserlandHleCall& ready, bool available) {
        if (!available) {
            completion(ready, false);
            return;
        }
        const auto lease = program_wait(ready);
        std::shared_ptr<
            GlesValueResult<std::optional<GlesProgramWorker::Limits>>>
            result;
        try {
            const auto* context = current_context(ready);
            result = program_renderer_->enqueue_limits(context ? context->gpu_priority : 1U);
        } catch (...) {
            lease->consume();
            completion(ready, false);
            return;
        }
        if (!result) {
            ready.suspend_for_host(
                [] {
                    return gles_host_work_capacity(
                        sizeof(std::optional<GlesProgramWorker::Limits>));
                },
                [this, completion](UserlandHleCall& resumed) {
                    with_program_limits(resumed, completion);
                });
            return;
        }
        lease->result = result->completion;
        lease->complete_core = [this, result, owner = renderer_owner_] {
            if (owner == renderer_owner_)
                program_limits_ = result->completion->succeeded()
                                      ? result->value
                                      : std::nullopt;
        };
        park_program_job(
            ready, lease, [this, completion](UserlandHleCall& resumed) {
                completion(resumed, program_limits_.has_value());
            });
    });
}

void OpenGlesHle::enqueue_program_link(UserlandHleCall& call,
    std::uint32_t name, bool restore, ProgramCompletion completion)
{
    const auto lease = program_wait(call);
    const auto* declaration = programs_.program(name);
    if (!declaration) {
        lease->consume();
        completion(call, false);
        return;
    }
    std::shared_ptr<GlesValueResult<GlesProgramWorker::LinkedProgram>> result;
    try {
        const auto* context = current_context(call);
        result = program_renderer_->enqueue_link(name,
            programs_.shader_source(name, gles_abi::vertex_shader),
            programs_.shader_source(name, gles_abi::fragment_shader),
            declaration->attributes, context ? context->gpu_priority : 1U);
    } catch (const std::exception& failure) {
        program_renderer_error_ = failure.what();
        if (!restore) {
            auto* failed = programs_.program(name);
            failed->linked = false;
            failed->native_execution = false;
            failed->info_log = program_renderer_error_;
        }
        lease->consume();
        completion(call, false);
        return;
    }
    if (!result) {
        call.suspend_for_host(
            [] {
                return gles_host_work_capacity(
                    GlesProgramWorker::link_result_bytes);
            },
            [this, name, restore, completion](UserlandHleCall& resumed) {
                enqueue_program_link(resumed, name, restore, completion);
            });
        return;
    }
    lease->result = result->completion;
    lease->complete_core = [this, result, owner = renderer_owner_, name,
                               restore] {
        if (owner != renderer_owner_)
            return;
        try {
            const auto completed = result->completion->succeeded();
            program_renderer_->record_program(
                name, completed && result->value.present);
            if (restore)
                return; // inherited declarations/uniforms survive host
                        // restoration
            auto* program = programs_.program(name);
            if (!program)
                return;
            auto& linked = result->value.result;
            program->linked = completed && linked.linked;
            program->native_execution = program->linked;
            program->info_log = completed ? std::move(linked.log)
                                          : "GLES link execution failed";
            if (program->linked) {
                program->attributes = std::move(linked.attributes);
                program->active_attributes =
                    std::move(linked.active_attributes);
                program->active_uniforms = std::move(linked.active_uniforms);
                program->uniform_blocks = std::move(linked.uniform_blocks);
                program->fragment_locations =
                    std::move(linked.fragment_locations);
                programs_.initialize_uniforms(*program);
                programs_.refresh_draw_attributes(name);
            }
        } catch (...) {
            if (!restore)
                if (auto* failed = programs_.program(name)) {
                    failed->linked = false;
                    failed->native_execution = false;
                }
            throw;
        }
    };
    park_program_job(
        call, lease, [result, completion](UserlandHleCall& resumed) {
            completion(resumed,
                result->completion->succeeded() && result->value.result.linked);
        });
}

void OpenGlesHle::link_program(UserlandHleCall& call)
{
    const auto name = call.argument(0);
    if (!programs_.program(name)) {
        set_gl_error(call, gles_abi::invalid_value);
        return;
    }
    if (const auto* context = current_context(call);
        context && context->feedback().capturing() &&
        context->feedback().program == name)
        return set_gl_error(call, gles_abi::invalid_operation);
    static_cast<void>(programs_.link(name));
    finish_program_link(call);
}

void OpenGlesHle::finish_program_link(UserlandHleCall& call,
    std::shared_ptr<const GlesProgramState::BinaryState> saved)
{
    const auto name = call.argument(0);
    auto* prepared = programs_.program(name);
    prepared->native_execution = false;
    programs_.refresh_linked_mask(name);
    // The host compiler links complete programs. Single separable stages
    // retain the guest linker's interface and typed uniforms.
    if (!prepared->linked ||
        (prepared->separable && (prepared->vertex_source.empty() ||
                                    prepared->fragment_source.empty()))) {
        if (saved && prepared->linked)
            prepared->restore_values(*saved);
        sync_guest_frontend(call.memory());
        return;
    }
    // Simple programs have a complete raster executable even when the
    // optional host compiler rejects the shader or cannot start.
    const auto& profile = prepared->interface_profile;
    auto fallback = !profile.requires_glsl_execution &&
            profile.position_attribute == "vertex_position"
        ? std::make_shared<GlesProgramState::Program>(*prepared) : nullptr;
    prepared->linked = false;
    programs_.refresh_linked_mask(name);
    sync_guest_frontend(call.memory());
    auto finish = [this, name, saved, fallback](UserlandHleCall& completed, bool linked) {
        auto* program = programs_.program(name);
        if (program) {
            if ((!linked || !program->linked) && fallback)
                *program = std::move(*fallback);
            if (program->linked && saved)
                program->restore_values(*saved);
            if (!program->linked)
                completed.output().marker("[gles] GLSL link failed: " + program->info_log);
        }
        programs_.refresh_linked_mask(name);
        sync_guest_frontend(completed.memory());
    };
    with_program_renderer(call, [this, name, finish](UserlandHleCall& ready, bool available) {
        if (available)
            return enqueue_program_link(ready, name, false, finish);
        if (auto* failed = programs_.program(name))
            failed->info_log = program_renderer_error_;
        finish(ready, false);
    });
}

void OpenGlesHle::restore_program_for_draw(UserlandHleCall& call, bool indexed)
{
    const auto* context = current_context(call);
    const auto name = context ? context->current_program : 0U;
    with_program_renderer(
        call, [this, name, indexed](UserlandHleCall& ready, bool available) {
            if (!available) {
                set_gl_error(ready, gles_abi::invalid_operation);
                return;
            }
            const auto finish = [this, indexed](
                                    UserlandHleCall& resumed, bool linked) {
                if (linked)
                    draw(resumed, indexed);
                else
                    set_gl_error(resumed, gles_abi::invalid_operation);
            };
            if (program_renderer_->contains(name))
                finish(ready, true);
            else
                enqueue_program_link(ready, name, true, finish);
        });
}

void OpenGlesHle::delete_program(UserlandHleCall& call)
{
    const auto name = call.argument(0);
    if (!name)
        return;
    const auto* program = programs_.program(name);
    if (!program)
        return set_gl_error(call, programs_.is_shader(name)
                                      ? gles_abi::invalid_operation
                                      : gles_abi::invalid_value);
    // Legacy programs without an executable have no installed shader
    // state to retain. Real executables stay bound until their last release.
    const bool release_bindings = program->linked && !program->has_executable();
    std::vector<std::uint32_t> retired;
    programs_.delete_program(name);
    if (!programs_.is_program(name)) {
        retired.push_back(name);
    } else if (release_bindings) {
        for (auto& [id, context] : contexts_) {
            static_cast<void>(id);
            if (context.current_program == name)
                change_program_binding(context.current_program, 0, retired);
        }
    }
    sync_guest_frontend(call.memory());
    erase_host_programs(call, std::move(retired));
}

void OpenGlesHle::change_program_binding(std::uint32_t& binding,
    std::uint32_t name, std::vector<std::uint32_t>& retired)
{
    if (binding == name)
        return;
    if (name)
        ++programs_.program(name)->bindings;
    const auto previous = std::exchange(binding, name);
    if (programs_.unbind(previous))
        retired.push_back(previous);
}

// Deleting a pipeline or context can release several last references. Only
// park one erase at a time, keeping the remaining names in the continuation.
void OpenGlesHle::erase_host_programs(
    UserlandHleCall& call, std::vector<std::uint32_t> names,
    UserlandHleRegistry::Handler completion)
{
    while (!names.empty()) {
        for (auto& [id, context] : contexts_) {
            static_cast<void>(id);
            context.object_labels.erase({ 0x8b40U, names.back() });
        }
        if (program_renderer_ && program_renderer_->contains(names.back()))
            break;
        names.pop_back();
    }
    if (names.empty()) {
        if (completion)
            completion(call);
        return;
    }
    const auto name = names.back();
    const auto lease = program_wait(call);
    std::shared_ptr<GlesValueResult<GlesProgramWorker::ErasedProgram>> result;
    try {
        const auto* context = current_context(call);
        result = program_renderer_->enqueue_erase(name, context ? context->gpu_priority : 1U);
    } catch (...) {
        lease->consume();
        set_gl_error(call, gles_abi::invalid_operation);
        if (completion)
            completion(call);
        return;
    }
    if (!result) {
        call.suspend_for_host(
            [] {
                return gles_host_work_capacity(
                    sizeof(GlesProgramWorker::ErasedProgram));
            },
            [this, names = std::move(names),
                completion = std::move(completion)](
                UserlandHleCall& resumed) mutable {
                erase_host_programs(
                    resumed, std::move(names), std::move(completion));
            });
        return;
    }
    lease->result = result->completion;
    lease->complete_core = [this, result, name, owner = renderer_owner_] {
        if (owner == renderer_owner_)
            program_renderer_->record_program(
                name, result->completion->succeeded() && result->value.present);
    };
    names.pop_back();
    park_program_job(call, lease,
        [this, result, names = std::move(names),
            completion = std::move(completion)](
            UserlandHleCall& resumed) mutable {
            if (!result->completion->succeeded() || !result->value.erased)
                set_gl_error(resumed, gles_abi::invalid_operation);
            erase_host_programs(
                resumed, std::move(names), std::move(completion));
        });
}

void OpenGlesHle::shader_precision(UserlandHleCall& call)
{
    const auto shader = call.argument(0), type = call.argument(1);
    if ((shader != gles_abi::vertex_shader &&
            shader != gles_abi::fragment_shader) ||
        type < 0x8df0U || type > 0x8df5U) {
        set_gl_error(call, gles_abi::invalid_enum);
        return;
    }
    with_program_renderer(call, [this, shader, type](
                                    UserlandHleCall& ready, bool available) {
        if (!available) {
            set_gl_error(ready, gles_abi::invalid_operation);
            return;
        }
        using Value = std::optional<std::array<std::int32_t, 3>>;
        const auto lease = program_wait(ready);
        std::shared_ptr<GlesValueResult<Value>> result;
        try {
            const auto* context = current_context(ready);
            result = program_renderer_->enqueue_precision(shader, type,
                context ? context->gpu_priority : 1U);
        } catch (...) {
            lease->consume();
            set_gl_error(ready, gles_abi::invalid_operation);
            return;
        }
        if (!result) {
            ready.suspend_for_host(
                [] { return gles_host_work_capacity(sizeof(Value)); },
                [this](
                    UserlandHleCall& resumed) { shader_precision(resumed); });
            return;
        }
        lease->result = result->completion;
        park_program_job(
            ready, lease, [this, result](UserlandHleCall& resumed) {
                if (!result->completion->succeeded() || !result->value) {
                    set_gl_error(resumed, gles_abi::invalid_operation);
                    return;
                }
                const auto& value = *result->value;
                const auto output = resumed.argument(2);
                if (!output ||
                    output > std::numeric_limits<std::uint32_t>::max() - 4U ||
                    !resumed.argument(3) ||
                    !resumed.memory().write32(
                        output, static_cast<std::uint32_t>(value[0])) ||
                    !resumed.memory().write32(
                        output + 4U, static_cast<std::uint32_t>(value[1])) ||
                    !resumed.memory().write32(resumed.argument(3),
                        static_cast<std::uint32_t>(value[2])))
                    set_gl_error(resumed, gles_abi::invalid_value);
            });
    });
}

} // namespace ilemu
