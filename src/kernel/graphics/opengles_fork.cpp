// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <algorithm>
#include <set>

#include "foundation/cpu.hpp"
#include "kernel/opengles_hle.hpp"

namespace ilemu {
bool OpenGlesHle::fork_preparation_required() const
{
    const bool depth = std::ranges::any_of(surfaces_, [](const auto& entry) {
        return entry.second.depth.has_value();
    }) || std::ranges::any_of(contexts_, [](const auto& entry) {
        return std::ranges::any_of(entry.second.sharegroup->renderbuffers,
            [](const auto& buffer) { return buffer.second.depth.has_value(); });
    });
    return depth || (guest_ && guest_->mapping.valid()) ||
           !pending_targets_.empty() || program_flush_failed_ ||
           !pending_frame_draws_.empty() ||
           (sync_lease_ && !sync_lease_->consumed);
}

void OpenGlesHle::prepare_fork(UserlandHleCall& call,
    std::function<void(UserlandHleCall&, bool)> completion)
{
    bool prepared = false;
    try {
        drain_guest_frontend(call);
        service_graphics_completions();
        if (program_flush_failed_) {
            prepared = false;
        } else if (sync_lease_ && !sync_lease_->consumed) {
            const auto lease = sync_lease_;
            call.suspend_for_host([lease] { return lease->ready(); },
                [this, completion](UserlandHleCall& resumed) {
                    prepare_fork(resumed, completion);
                },
                lease->result ? lease->result->ticket() : HostCompletionTicket { });
            return;
        } else if (const auto dependency = frame_draw_dependency()) {
            call.suspend_for_host([dependency] { return dependency->ready(); },
                [this, completion](UserlandHleCall& resumed) {
                    prepare_fork(resumed, completion);
                }, dependency->ticket());
            return;
        } else if (!pending_targets_.empty()) {
            await_program_flush(
                call, [this, completion](UserlandHleCall& resumed) {
                    prepare_fork(resumed, completion);
                }, FlushScope::Process);
            return;
        } else {
            // After color publication, ask each live depth incarnation's
            // last writer for an immutable image on the same render FIFO.
            std::set<std::shared_ptr<GlesDepthStorage>> planes;
            for (const auto& [name, surface] : surfaces_)
                if (surface.depth)
                    planes.insert(surface.depth->identity);
            for (const auto& [handle, context] : contexts_)
                for (const auto& [name, buffer] : context.sharegroup->renderbuffers)
                    if (buffer.depth)
                        planes.insert(buffer.depth->identity);
            if (!planes.empty()) {
                submit_host_work_async(call, 0,
                    [planes = std::move(planes)](DisplayFrame&) {
                        return std::ranges::all_of(planes, [](const auto& plane) {
                            return plane->synchronize();
                        });
                    },
                    [completion](UserlandHleCall& resumed, const auto& result) {
                        completion(resumed, result && result->succeeded());
                    });
                return;
            }
            prepared = true;
        }
    } catch (...) {
        // Failed admission/observation does not release accepted GPU work.
        // Other threads' existing leases keep their original observers.
        cancel_pending_work(call.cpu().processor_id());
    }
    // The kernel continuation may publish a child. Never call it a second
    // time if a later, non-graphics part of that publication throws.
    completion(call, prepared);
}
} // namespace ilemu
