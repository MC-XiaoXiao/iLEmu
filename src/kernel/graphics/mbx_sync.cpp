// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/mbx2d_hle.hpp"

#include "foundation/cpu.hpp"
#include "graphics/display.hpp"
#include "graphics/gles_renderer.hpp"
#include "graphics/presentation_tracker.hpp"

#include <functional>
#include <stdexcept>
#include <utility>

namespace ilemu {
namespace {
    struct SubmissionBackend {
        // The encoder can reference its renderer; destruction order is
        // explicit.
        std::shared_ptr<GlesRenderer> renderer;
        std::shared_ptr<GlesRendererOwner> lifetime;
        std::shared_ptr<CommandEncoder> encoder;

        bool execute(bool finish_gpu, bool finish_observed,
            std::span<const HostSurfaceKey> retired) const
        {
            if (!finish_gpu)
                return encoder && encoder->submit(PerfSubmitReason::MbxFlush);
            if (!encoder ||
                (!finish_observed && !encoder->finish(PerfSubmitReason::MbxFinish)))
                return false;
            return renderer && renderer->release(retired);
        }
    };
} // namespace

void Mbx2dHle::service_graphics_completions()
{
    if (sync_lease_ && sync_lease_->cancelled && sync_lease_->ready()) {
        sync_lease_->consume();
        sync_lease_.reset();
    }
}

void Mbx2dHle::cancel_pending_work()
{
    if (sync_lease_) {
        sync_lease_->cancelled = true;
        sync_lease_->complete_core = { };
    }
}

void Mbx2dHle::retire_thread(std::size_t processor)
{
    if (sync_lease_ && sync_lease_->owner == processor)
        sync_lease_->cancelled = true;
}

bool Mbx2dHle::submission_destination_live(
    UserlandHleCall& call, const SubmissionPlan& plan)
{
    const auto* state = select_state(call, plan.context_api);
    if (!state)
        return false;
    const auto current = resolve(state->destination);
    if (current.has_value() != plan.has_destination)
        return false;
    if (!current)
        return true;
    if (current->core_surface_id != plan.surface_id ||
        current->width != plan.width || current->height != plan.height ||
        current->framebuffer != plan.framebuffer ||
        (plan.destination && current->host_surface != plan.destination))
        return false;
    if (plan.surface_id != 0) {
        const auto backing = surface_store_->find(plan.surface_id);
        if (!backing ||
            backing->provenance.publication_sequence != plan.publication)
            return false;
    }
    return true;
}

void Mbx2dHle::submit(
    UserlandHleCall& call, SubmissionKind kind, bool context_api)
{
    // Capture once before admission. A later guest setter belongs to the
    // next command, including when this submission has to suspend.
    if (!context_api && kind != SubmissionKind::Terminate && guest_ && guest_->extended &&
        !guest_->snapshot(call.memory(), *this, true)) {
        call.set_return(mbx2d_abi::failure);
        return;
    }
    auto lease = std::make_shared<GraphicsCallLease>();
    lease->owner = call.cpu().processor_id();
    auto plan = std::make_shared<SubmissionPlan>();
    plan->owner = renderer_owner_;
    plan->kind = kind;
    plan->context_api = context_api;
    const auto* state = select_state(call, context_api);
    if (!state) {
        call.set_return(mbx2d_abi::failure);
        return;
    }
    const auto destination = resolve(state->destination);
    plan->has_destination = destination.has_value();
    if (destination) {
        plan->destination = destination->host_surface;
        plan->surface_id = destination->core_surface_id;
        plan->width = destination->width;
        plan->height = destination->height;
        plan->framebuffer = destination->framebuffer;
        if (destination->backing)
            plan->publication =
                destination->backing->provenance.publication_sequence;
    }
    // A flush only enqueues pending work. Finish and swap still need
    // their own GPU wait or presentation, even after a compositor submit.
    if (kind == SubmissionKind::Flush && command_encoder_ && host_graphics_ &&
        GlesCopyAssist::compositor_covers_flush(*host_graphics_)) {
        const auto live = submission_destination_live(call, *plan);
        if (live)
            submit_destination(call, context_api);
        call.set_return(live ? mbx2d_abi::success : mbx2d_abi::failure);
        return;
    }
    // The private store stays gated while this plan is pending. Cancellation
    // before admission or failure before cleanup returns the owned snapshot.
    lease->complete_core = [this, plan] {
        if ((plan->kind == SubmissionKind::Finish ||
                plan->kind == SubmissionKind::Terminate) &&
            plan->prepared && (!plan->accepted || !plan->retired_completed) &&
            plan->owner == renderer_owner_)
            retired_client_host_sources_.swap(plan->retired);
    };
    sync_lease_ = lease;
    await_submission(call, std::move(lease), std::move(plan));
}

void Mbx2dHle::await_submission(UserlandHleCall& call,
    std::shared_ptr<GraphicsCallLease> lease, std::shared_ptr<SubmissionPlan> plan)
{
    constexpr std::size_t payload_limit = 64U * 1024U * 1024U;
    std::shared_ptr<GlesWorkResult> result;
    try {
        if (plan->owner != renderer_owner_ || lease->cancelled || lease->consumed)
            throw std::runtime_error { "stale MBX submission" };
        const auto finish_gpu = plan->kind == SubmissionKind::Finish ||
                                plan->kind == SubmissionKind::Terminate;
        if (!plan->prepared) {
            const auto capacity = finish_gpu
                                      ? retired_client_host_sources_.capacity()
                                      : 0;
            if (capacity > payload_limit / sizeof(HostSurfaceKey)) {
                lease->consume();
                call.set_return(mbx2d_abi::failure);
                return;
            }
            plan->bytes = capacity * sizeof(HostSurfaceKey);
            plan->credit = reserve_gles_host_preparation(plan->bytes);
            if (!plan->credit) {
                call.suspend_for_host(
                    [bytes = plan->bytes] {
                        return gles_host_preparation_capacity(bytes);
                    },
                    [this, lease, plan](UserlandHleCall& resumed) {
                        await_submission(resumed, lease, plan);
                    });
                return;
            }
            if (finish_gpu)
                plan->retired.swap(retired_client_host_sources_);
            plan->prepared = true;
        }
        SubmissionBackend backend { host_graphics_, renderer_lifetime_, command_encoder_ };
        std::function<bool()> prepare_assist;
        // Bound work on the serial owner. Bulk retirement and teardown
        // always stay on the worker, even when their fence is signaled.
        if (plan->kind == SubmissionKind::Finish && plan->retired.size() <= 2 &&
            backend.encoder && GlesCopyAssist::available()) {
            prepare_assist = [backend, plan] {
                // Only the exclusive owner can complete the fence here. The
                // same queued command still retires every selected surface.
                plan->finish_observed = backend.encoder->try_finish();
                return plan->finish_observed;
            };
        }
        result = enqueue_gles_host_work(
            0,
            [backend = std::move(backend), plan, finish_gpu](DisplayFrame&) {
                const auto complete = backend.execute(
                    finish_gpu, plan->finish_observed, plan->retired);
                plan->retired_completed = complete;
                return complete;
            },
            plan->bytes, std::move(prepare_assist));
    } catch (...) {
        lease->consume();
        call.set_return(mbx2d_abi::failure);
        return;
    }
    if (!result) {
        call.suspend_for_host(
            [bytes = plan->bytes] { return gles_host_work_capacity(0, bytes); },
            [this, lease, plan](UserlandHleCall& resumed) {
                await_submission(resumed, lease, plan);
            });
        return;
    }
    plan->accepted = true;
    lease->result = result;
    call.suspend_for_host([result] { return result->ready(); },
        [this, result, lease, plan](UserlandHleCall& resumed) {
            const auto terminate = plan->kind == SubmissionKind::Terminate;
            const auto same_owner = plan->owner == renderer_owner_;
            bool success = result->succeeded() && same_owner &&
                           (terminate || submission_destination_live(resumed, *plan));
            lease->consume();
            if (same_owner && terminate) {
                // Terminate releases the renderer, not the guest image.
                // Keep installed branches and retire cached handles before
                // the next Initialize can reuse their numeric values.
                if (guest_ && guest_->data && !guest_->clear(resumed))
                    success = false;
                reset_renderer();
            } else if (success) {
                submit_destination(resumed, plan->context_api);
                if (plan->kind == SubmissionKind::Swap && display_ &&
                    (!presentation_tracker_ ||
                        !presentation_tracker_->has_presented_frame()))
                    display_->present(resumed.process_id());
            }
            resumed.set_return(
                success ? mbx2d_abi::success : mbx2d_abi::failure);
        },
        result->sequence());
}

} // namespace ilemu
