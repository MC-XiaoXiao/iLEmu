/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

struct AsyncState {
    IlemuA32AsyncChannel *frames;
    IlemuA32RunRequest request;
    IlemuA32RunResult result;
    IlemuKernelView view;
    // Owner-only. A paused RUN can resume even after its timer was shortened.
    uint64_t run_deadline_ns;
    uint32_t generation, count;
    unsigned slow_requests;
    bool worker, view_current;
    uint32_t dirty[ILEMU_A32_MAX_DIRTY_PAGES];
};
