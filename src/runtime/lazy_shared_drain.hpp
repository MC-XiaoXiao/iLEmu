// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "lazy_shared_receipt.hpp"

#include "foundation/surface_publication_gate.hpp"
#include "graphics/gles_program_renderer.hpp"
#include "graphics/surface_store.hpp"

#include <chrono>

namespace ilemu::runtime_detail {

using LazyDrawReceipt = LazySharedDrawReceipt<GlesDeferredDrawStatus,
    GlesValueResult<GlesDeferredDrawStatus>>;

inline void wait_for_lazy_ticket(const GlesWorkResult& ticket)
{
    for (;;) {
        const auto generation = gles_completion_generation();
        if (ticket.ready())
            return;
        wait_gles_host_activity(generation, std::chrono::milliseconds(100));
    }
}

inline std::mutex& lazy_drain_mutex()
{
    static std::mutex mutex;
    return mutex;
}

inline bool drain_lazy_shared_draw(LazyDrawReceipt& receipt, GlesProgramWorker& worker,
    GlesRenderTargetKey key, const SurfaceStore::SharedPages& shared,
    std::uint32_t width, std::uint32_t height,
    const SurfacePublicationGate::Publication& authority, bool* cleanup_failed = nullptr,
    std::uint64_t* published_sequence = nullptr)
{
    // Multiple workers may be pending, but the FIFO reserves one emergency
    // readback/discard slot. Release its result before admitting another.
    const std::lock_guard lock(lazy_drain_mutex());
    if (published_sequence)
        *published_sequence = 0;
    wait_for_lazy_ticket(*receipt.ticket->completion);
    const auto status = receipt.settle();
    const auto discard = [&](std::uint64_t sequence) {
        try {
            const auto cleanup = worker.enqueue_discard_deferred_cpu(key, sequence);
            if (cleanup) {
                wait_for_lazy_ticket(*cleanup);
                if (cleanup->succeeded())
                    return false;
            }
        } catch (...) {
        }
        // The gate remains closed even if the backend is shutting down or a
        // driver failure prevents retiring the affected target.
        if (cleanup_failed)
            *cleanup_failed = true;
        return false;
    };
    if (status == GlesDeferredDrawStatus::Failed)
        return discard(receipt.ticket->completion->sequence());
    const auto sequence = receipt.sequence(status);
    if (!sequence)
        return true;

    std::shared_ptr<GlesValueResult<HostRectangle>> ticket;
    try {
        ticket = worker.enqueue_deferred_cpu_readback(key, sequence, width, height);
        if (ticket)
            wait_for_lazy_ticket(*ticket->completion);
    } catch (...) {
    }
    // A completed FIFO closure can briefly retain the result after waking
    // us. Return the emergency credit explicitly before unlocking the drain.
    auto credit = ticket ? std::exchange(ticket->completion->release_credit, {})
                         : std::function<void()> {};
    struct Release {
        std::function<void()>& credit;
        ~Release() { if (credit) credit(); }
    } release { credit };
    if (!ticket || !ticket->completion->succeeded()) {
        ticket.reset();
        return discard(sequence);
    }
    const auto& area = ticket->value;
    if (area.width == 0 && area.height == 0 && ticket->completion->frame.pixels.empty())
        return true;
    if (!SurfaceStore::publish_deferred_shared_argb(shared, std::move(ticket->completion->frame.pixels),
            area, authority))
        return false;
    if (published_sequence)
        *published_sequence = sequence;
    return true;
}

} // namespace ilemu::runtime_detail
