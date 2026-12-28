// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "foundation/cpu.hpp"
#include "kernel/opengles_hle.hpp"

namespace ilemu {
bool OpenGlesHle::fork_preparation_required() const
{
    return (guest_ && guest_->mapping.valid()) ||
           !retired_guest_programs_.empty() ||
           !pending_program_targets_.empty() || program_flush_failed_ ||
           !pending_frame_draws_.empty() ||
           (sync_lease_ && !sync_lease_->consumed);
}

void OpenGlesHle::prepare_fork(UserlandHleCall& call,
    std::function<void(UserlandHleCall&, bool)> completion)
{
    bool prepared = false;
    try {
        const Handler retry = [this, completion](UserlandHleCall& resumed) {
            prepare_fork(resumed, completion);
        };
        const bool drained = drain_guest_records(call.memory(), &call, { &retry, false });
        if (call.has_pending_completion())
            return;
        service_graphics_completions();
        if (!drained || program_flush_failed_) {
            prepared = false;
        } else if (sync_lease_ && !sync_lease_->consumed) {
            const auto lease = sync_lease_;
            call.suspend_for_host([lease] { return lease->ready(); },
                [this, completion](UserlandHleCall& resumed) {
                    prepare_fork(resumed, completion);
                },
                lease->result ? lease->result->ticket() : HostCompletionTicket { });
            return;
        } else if (!retired_guest_programs_.empty()) {
            erase_host_programs(call,
                std::exchange(retired_guest_programs_, { }),
                [this, completion](UserlandHleCall& resumed) {
                    prepare_fork(resumed, completion);
                });
            return;
        } else if (const auto dependency = frame_draw_dependency()) {
            call.suspend_for_host([dependency] { return dependency->ready(); },
                [this, completion](UserlandHleCall& resumed) {
                    prepare_fork(resumed, completion);
                }, dependency->ticket());
            return;
        } else if (!pending_program_targets_.empty()) {
            await_program_flush(
                call, [this, completion](UserlandHleCall& resumed) {
                    prepare_fork(resumed, completion);
                });
            return;
        } else
            prepared = true;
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
