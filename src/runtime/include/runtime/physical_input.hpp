/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "execution/cooperation.hpp"

#include <functional>
#include <mutex>
#include <utility>
#if defined(__linux__) || defined(__ANDROID__)
#include <pthread.h>
#endif

namespace ilemu {

inline void name_runtime_thread(const char* name)
{
#if defined(__linux__) || defined(__ANDROID__)
    static_cast<void>(pthread_setname_np(pthread_self(), name));
#else
    static_cast<void>(name);
#endif
}

// One producer mailbox per frontend. Only its control thread installs a
// binding. Unregister synchronizes with the final notification before teardown.
struct PhysicalInput {
    execution::GuestCooperationSignal generation;
    std::mutex mutex;
    std::function<void()> interrupt;
    inline static thread_local PhysicalInput* current { };

    void publish()
    {
        generation.notify();
        interrupt_wait();
    }

    // A mailbox may publish the generation under its lock, then interrupt
    // the graphics wait after releasing it.
    void interrupt_wait()
    {
        std::lock_guard lock { mutex };
        if (interrupt)
            interrupt();
    }

    class Binding {
    public:
        Binding(PhysicalInput* input, std::function<void()> notify) : input_ { input }
        {
            if (input_) {
                std::lock_guard lock { input_->mutex };
                input_->interrupt = std::move(notify);
            }
        }
        ~Binding()
        {
            if (input_) {
                std::lock_guard lock { input_->mutex };
                input_->interrupt = {};
            }
        }
        Binding(const Binding&) = delete;
        Binding& operator=(const Binding&) = delete;
    private:
        PhysicalInput* input_;
    };
};
} // namespace ilemu
