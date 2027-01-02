// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "debug/control_channel.hpp"
#include "runtime/physical_input.hpp"
#include "graphics/display.hpp"
#include "graphics/display_presenter.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace ilemu {

// Frontend resources stay on the creating owner. Only the Guest control loop
// moves; input and commands are retained values, while frames use the original
// presenter's mailbox directly. No task is posted per Guest scheduling turn.
class HostEventOwner {
    static constexpr std::size_t max_queued_commands = 256;
    class Display;
    class Control;
    enum class NativeWait { None, Display, Control };
    struct State {
        const std::thread::id owner { std::this_thread::get_id() };
        std::mutex mutex;
        std::condition_variable owner_changed, guest_changed;
        std::deque<std::function<void()>> tasks;
        std::uint64_t owner_generation { };
        std::atomic_uint64_t event_generation_atomic { };
        std::atomic_bool running_atomic { true }, has_display_input { }, has_commands { };
        std::atomic<bool> active { false }, stopping { false };
        std::atomic<bool> control_input_pending { false };
        bool jit_control_input { true };
        bool closed { false }, done { false };
        std::exception_ptr ui_error, guest_error;
        Display* display { };
        Control* control { };
        DisplayPresenter* native_display { };
        ControlChannel* native_control { };
        NativeWait owner_wait { NativeWait::None };
        bool owner_sleeping { };
        std::size_t guest_waiters { };
        bool guest_waiting { }, display_wait_unflushed { };
        std::uint64_t guest_wait_generation { };
        std::chrono::steady_clock::time_point guest_wait_deadline;

        PhysicalInput physical_input;
        std::vector<TextInput> text;
        std::vector<TouchInput> touch;
        std::vector<SystemButtonInput> buttons;
        std::vector<RingerSwitchInput> ringer;
        std::vector<LiveControlCommand> commands;

        template <class F>
        auto invoke(F&& function) -> std::invoke_result_t<F>
        {
            if (std::this_thread::get_id() == owner)
                return std::forward<F>(function)();
            using R = std::invoke_result_t<F>;
            auto task = std::make_shared<std::packaged_task<R()>>(
                [this, fn = std::forward<F>(function)]() mutable -> R {
                    {
                        std::lock_guard lock { mutex };
                        if (ui_error)
                            std::rethrow_exception(ui_error);
                    }
                    return fn();
                });
            auto future = task->get_future();
            {
                std::lock_guard lock { mutex };
                if (!active.load(std::memory_order_relaxed))
                    throw std::logic_error { "frontend owner is not pumping" };
                if (ui_error)
                    std::rethrow_exception(ui_error);
                tasks.emplace_back([task] { (*task)(); });
                ++owner_generation;
            }
            notify_owner();
            return future.get();
        }
        template<class T> std::vector<T> drain(std::vector<T>& queue)
        {
            if (!has_display_input.load(std::memory_order_acquire))
                return {};
            std::lock_guard lock { mutex };
            auto result = std::exchange(queue, {});
            has_display_input.store(!text.empty() || !touch.empty() || !buttons.empty() ||
                !ringer.empty(), std::memory_order_release);
            return result;
        }
        bool pending_locked() const
        {
            return !text.empty() || !touch.empty() || !buttons.empty() || !ringer.empty() || !commands.empty();
        }
        void notify_owner()
        {
            DisplayPresenter* display_wake { };
            ControlChannel* control_wake { };
            bool wake_cv;
            {
                std::lock_guard lock { mutex };
                wake_cv = !jit_control_input || owner_sleeping;
                if (owner_wait == NativeWait::Display)
                    display_wake = native_display;
                else if (owner_wait == NativeWait::Control)
                    control_wake = native_control;
            }
            if (wake_cv)
                owner_changed.notify_one();
            // The adapter is armed under mutex before unlocking to enter its
            // wait. Its existing retained wake covers that crossing window.
            if (display_wake)
                display_wake->wake_event_wait();
            if (control_wake)
                control_wake->wake_event_wait();
        }
        void wake_owner(bool display_wait_only = false)
        {
            {
                std::lock_guard lock { mutex };
                if (display_wait_only && owner_wait != NativeWait::Display)
                    return;
                ++owner_generation;
            }
            notify_owner();
        }
        void wake_guest(bool host_completion = false) noexcept
        {
            bool wake, interrupt_owner;
            {
                std::lock_guard lock { mutex };
                event_generation_atomic.fetch_add(1, std::memory_order_release);
                wake = !jit_control_input || guest_waiters != 0;
                // Changing the generation also disarms a native wait that
                // hasn't started yet. Only interrupt one already armed.
                interrupt_owner = host_completion && guest_waiting && owner_wait != NativeWait::None;
                if (interrupt_owner)
                    ++owner_generation;
            }
            if (wake)
                guest_changed.notify_all();
            if (interrupt_owner)
                notify_owner();
        }
        void wait_guest(std::chrono::nanoseconds timeout, std::uint64_t polled)
        {
            std::unique_lock lock { mutex };
            const auto ready = [&] { return event_generation_atomic != polled || pending_locked() || !running_atomic || stopping.load() || ui_error; };
            if (timeout <= std::chrono::nanoseconds::zero() || ready())
                return;
            const auto now = std::chrono::steady_clock::now();
            const auto maximum = std::chrono::steady_clock::time_point::max();
            guest_wait_deadline = timeout == std::chrono::nanoseconds::max()
                    || timeout >= maximum - now ? maximum : now + timeout;
            struct GuestWaiter {
                std::size_t& count;
                explicit GuestWaiter(std::size_t& waiters) : count { waiters } { ++count; }
                ~GuestWaiter() { --count; }
            };
            // For a short panel or input deadline the owner is already pumping
            // events. Keep direct frame admission open and avoid a round trip
            // through SDL. The generation retains wakes before the CV is armed.
            if (timeout <= std::chrono::milliseconds { 20 } &&
                !display_wait_unflushed) {
                GuestWaiter waiter { guest_waiters };
                guest_changed.wait_until(lock, guest_wait_deadline, ready);
                return;
            }
            guest_wait_generation = polled;
            guest_waiting = true;
            ++owner_generation;
            lock.unlock();
            notify_owner();
            lock.lock();
            std::exception_ptr error;
            try {
                GuestWaiter waiter { guest_waiters };
                if (guest_wait_deadline == maximum)
                    guest_changed.wait(lock, ready);
                else
                    guest_changed.wait_until(lock, guest_wait_deadline, ready);
            } catch (...) {
                error = std::current_exception();
            }
            guest_waiting = false;
            ++owner_generation;
            lock.unlock();
            notify_owner();
            lock.lock();
            // SDL idle wait closes direct admission. Rejoin the owner's first
            // poll before resuming Guest execution, just as the original
            // single-owner wait/poll loop did. Active turns never do this.
            GuestWaiter waiter { guest_waiters };
            guest_changed.wait(lock, [&] {
                return !display_wait_unflushed || ui_error || stopping.load();
            });
            if (error)
                std::rethrow_exception(error);
        }
        template <class T>
        static void append(std::vector<T>& into, std::vector<T> from)
        {
            if (into.empty())
                into = std::move(from);
            else
                for (auto& value : from)
                    into.push_back(std::move(value));
        }
    };
    class Display final : public DisplayPresenter {
        std::shared_ptr<State> state_;
        std::unique_ptr<DisplayPresenter> real_;
        const bool completion_wake_;
        std::uint64_t polled_ { };

    public:
        Display(std::shared_ptr<State> state, std::unique_ptr<DisplayPresenter> real)
            : state_ { std::move(state) }
            , real_ { std::move(real) }
            , completion_wake_ { real_->supports_completion_wake() }
        {
            state_->display = this;
            state_->native_display = real_.get();
        }
        ~Display() override
        {
            // run_guest_control joins before the session destroys adapters.
            state_->display = nullptr;
            state_->native_display = nullptr;
        }
        std::optional<VulkanPresenterConfiguration> vulkan_presenter_configuration() const override
        {
            return state_->invoke([this] { return real_->vulkan_presenter_configuration(); });
        }
        void set_host_graphics(std::shared_ptr<HostGraphicsDevice> graphics) override
        {
            state_->invoke([this, graphics = std::move(graphics)]() mutable { real_->set_host_graphics(std::move(graphics)); });
        }
        void set_measured_display_period(std::chrono::nanoseconds period) override
        {
            real_->set_measured_display_period(period);
        }
        void set_source_paced(bool paced) override
        {
            real_->set_source_paced(paced);
        }
        void present(DisplayFrame frame) override
        {
            // SdlDisplay admission already owns its frame mutex. Native direct
            // admission is closed by its owner before orientation/window work.
            // A full mailbox can block present, so wake an idle native owner
            // before submission as well as after a frame becomes visible.
            const bool jit = state_->active.load(std::memory_order_acquire) &&
                state_->jit_control_input;
            state_->wake_owner(/* display_wait_only */ jit);
            real_->present(std::move(frame));
            if (!jit || real_->needs_event_pump_after_present())
                state_->wake_owner();
        }
        void flush_presentation() override
        {
            state_->invoke([this] { real_->flush_presentation(); });
        }
        bool has_pending_presentation() override { return real_->has_pending_presentation(); }
        std::uint64_t presented_frames() const override { return real_->presented_frames(); }
        bool poll_events() override
        {
            if (!state_->active.load())
                collect();
            polled_ = state_->event_generation_atomic.load(std::memory_order_acquire);
            return state_->running_atomic.load(std::memory_order_acquire);
        }
        bool supports_completion_wake() const noexcept override { return completion_wake_; }
        void wake_event_wait() noexcept override
        {
            state_->wake_guest(/* host_completion */ true);
            if (!state_->active.load())
                real_->wake_event_wait();
        }
        bool wait_for_event(std::chrono::nanoseconds timeout) override
        {
            if (!state_->active.load())
                return real_->wait_for_event(timeout);
            state_->wait_guest(timeout, polled_);
            return state_->running_atomic.load(std::memory_order_acquire);
        }
        std::vector<TextInput> take_text_events() override
        {
            return state_->drain(state_->text);
        }
        std::vector<TouchInput> take_touch_events() override
        {
            return state_->drain(state_->touch);
        }
        std::vector<SystemButtonInput> take_button_events() override
        {
            return state_->drain(state_->buttons);
        }
        std::vector<RingerSwitchInput> take_ringer_switch_events() override
        {
            return state_->drain(state_->ringer);
        }
        void collect()
        {
            const auto running = real_->poll_events();
            auto text = real_->take_text_events();
            auto touch = real_->take_touch_events();
            auto buttons = real_->take_button_events();
            auto ringer = real_->take_ringer_switch_events();
            const bool input = !text.empty() || !touch.empty() || !buttons.empty() || !ringer.empty();
            bool changed = input;
            bool wake;
            {
                std::lock_guard lock { state_->mutex };
                const auto resumed = state_->display_wait_unflushed;
                state_->display_wait_unflushed = false;
                if (input)
                    state_->physical_input.generation.notify();
                changed |= state_->running_atomic != running;
                state_->running_atomic = running;
                if (!running)
                    state_->stopping.store(true);
                State::append(state_->text, std::move(text));
                State::append(state_->touch, std::move(touch));
                State::append(state_->buttons, std::move(buttons));
                State::append(state_->ringer, std::move(ringer));
                if (input)
                    state_->has_display_input.store(true, std::memory_order_release);
                if (changed)
                    ++state_->event_generation_atomic;
                wake = (changed || resumed) &&
                    (!state_->jit_control_input || state_->guest_waiters != 0);
            }
            if (wake)
                state_->guest_changed.notify_all();
            // GLES completion can hold its wake lock while entering this
            // mailbox. Never take that lock from inside the mailbox.
            if (input)
                state_->physical_input.interrupt_wait();
        }
    };
    class Control final : public ControlChannel {
        std::shared_ptr<State> state_;
        std::unique_ptr<ControlChannel> real_;
        // One native read may exceed the remaining mailbox space. Finish
        // delivering that read in order before polling the channel again.
        std::vector<LiveControlCommand> buffered_;
        std::size_t next_command_ { };
        const bool completion_wake_;
        std::uint64_t polled_ { };

        static bool interactive(const LiveControlCommand& command)
        {
            switch (command.kind) {
            case LiveControlCommandKind::Text:
            case LiveControlCommandKind::Touch:
            case LiveControlCommandKind::Gesture:
            case LiveControlCommandKind::Button:
            case LiveControlCommandKind::ButtonHold:
            case LiveControlCommandKind::ButtonClicks:
            case LiveControlCommandKind::UnlockHome:
            case LiveControlCommandKind::Home:
            case LiveControlCommandKind::Lock:
            case LiveControlCommandKind::VolumeUp:
            case LiveControlCommandKind::VolumeDown:
            case LiveControlCommandKind::RingerRing:
            case LiveControlCommandKind::RingerSilent:
                return true;
            default:
                return false;
            }
        }

    public:
        Control(std::shared_ptr<State> state, std::unique_ptr<ControlChannel> real)
            : state_ { std::move(state) }
            , real_ { std::move(real) }
            , completion_wake_ { real_->supports_completion_wake() }
        {
            state_->control = this;
            state_->native_control = real_.get();
            state_->closed = real_->closed();
        }
        ~Control() override
        {
            state_->control = nullptr;
            state_->native_control = nullptr;
        }
        std::vector<LiveControlCommand> poll() override
        {
            if (!state_->active.load())
                collect();
            polled_ = state_->event_generation_atomic.load(std::memory_order_acquire);
            if (!state_->has_commands.load(std::memory_order_acquire))
                return {};
            std::unique_lock lock { state_->mutex };
            auto commands = std::exchange(state_->commands, { });
            state_->has_commands.store(false, std::memory_order_release);
            if (state_->jit_control_input && commands.size() >= max_queued_commands &&
                state_->active.load()) {
                state_->control_input_pending.store(true, std::memory_order_release);
                lock.unlock();
                state_->wake_owner();
            }
            return commands;
        }
        bool supports_completion_wake() const noexcept override { return completion_wake_; }
        void wake_event_wait() noexcept override
        {
            state_->wake_guest(/* host_completion */ true);
            if (!state_->active.load())
                real_->wake_event_wait();
        }
        void wait_for(std::chrono::nanoseconds timeout) override
        {
            if (!state_->active.load())
                real_->wait_for(timeout);
            else
                state_->wait_guest(timeout, polled_);
        }
        bool closed() const override
        {
            std::lock_guard lock { state_->mutex };
            return state_->closed;
        }
        bool collect(std::size_t capacity = std::numeric_limits<std::size_t>::max())
        {
            if (buffered_.empty())
                buffered_ = real_->poll();
            std::vector<LiveControlCommand> commands;
            if (!next_command_ && buffered_.size() <= capacity) {
                commands = std::exchange(buffered_, { });
            } else {
                while (next_command_ < buffered_.size() && commands.size() < capacity)
                    commands.push_back(std::move(buffered_[next_command_++]));
                if (next_command_ == buffered_.size()) {
                    buffered_.clear();
                    next_command_ = 0;
                }
            }
            const bool closed = buffered_.empty() && real_->closed();
            // Publish again under the mailbox lock in case the guest
            // handled the Android wake before the command was collected.
            const bool input = std::any_of(commands.begin(), commands.end(), interactive);
            bool changed = !commands.empty();
            bool wake;
            {
                std::lock_guard lock { state_->mutex };
                if (input)
                    state_->physical_input.generation.notify();
                changed |= closed != state_->closed;
                state_->closed = closed;
                State::append(state_->commands, std::move(commands));
                state_->has_commands.store(!state_->commands.empty(), std::memory_order_release);
                if (changed)
                    ++state_->event_generation_atomic;
                wake = changed && (!state_->jit_control_input || state_->guest_waiters != 0);
            }
            if (wake)
                state_->guest_changed.notify_all();
            if (input)
                state_->physical_input.interrupt_wait();
            return changed;
        }
    };
    std::shared_ptr<State> state_ { std::make_shared<State>() };

public:
    bool stop_requested() const noexcept { return state_->stopping.load(); }
    // Interrupt current execution at admission. Collection publishes again
    // under the mailbox lock if the control thread beat the owner to the drain.
    void notify_display_input()
    {
        state_->physical_input.publish();
        state_->wake_owner();
    }
    void notify_control_input()
    {
        state_->control_input_pending.store(true, std::memory_order_release);
        state_->physical_input.publish();
        state_->wake_owner();
    }
    // Unlike text commands, requests with a reply cannot travel over the FIFO.
    bool post_control(LiveControlCommand command)
    {
        ControlChannel* control_wake { };
        {
            std::lock_guard lock { state_->mutex };
            if (state_->done || state_->stopping.load() ||
                state_->commands.size() >= max_queued_commands)
                return false;
            state_->commands.push_back(std::move(command));
            state_->has_commands.store(true, std::memory_order_release);
            if (!state_->active.load())
                control_wake = state_->native_control;
        }
        state_->physical_input.publish();
        state_->wake_guest(true);
        if (control_wake)
            control_wake->wake_event_wait();
        return true;
    }
    std::unique_ptr<DisplayPresenter> wrap_display(std::unique_ptr<DisplayPresenter> real)
    {
        return std::make_unique<Display>(state_, std::move(real));
    }
    std::unique_ptr<ControlChannel> wrap_control(std::unique_ptr<ControlChannel> real)
    {
        return std::make_unique<Control>(state_, std::move(real));
    }
    // Publishers of external_stop must also interrupt the native window wait;
    // Android's command path uses SdlDisplay's retained SDL user-event wake.
    void run_guest_control(const std::function<void(bool)>& control,
        const std::function<bool()>& external_stop, bool jit_control_input = true)
    {
        if (!state_->display) {
            state_->jit_control_input = jit_control_input;
            control(false);
            return;
        }
        if (std::this_thread::get_id() != state_->owner || state_->active.load())
            throw std::logic_error { "frontend owner control loop cannot overlap" };
        {
            std::lock_guard lock { state_->mutex };
            state_->done = false;
            state_->guest_error = { };
            state_->ui_error = { };
            state_->jit_control_input = jit_control_input;
            state_->active.store(true);
        }
        name_runtime_thread("ilemu-events");
        std::thread guest;
        try {
            guest = std::thread([&, state = state_] {
                PhysicalInput::current = &state->physical_input;
                std::exception_ptr error;
                try {
                    control(true);
                } catch (...) {
                    error = std::current_exception();
                }
                {
                    std::lock_guard lock { state->mutex };
                    state->guest_error = error;
                    state->done = true;
                    ++state->owner_generation;
                }
                state->notify_owner();
            });
        } catch (...) {
            state_->active.store(false);
            throw;
        }
        bool external_stop_forwarded { };
        // Android publishes touch/key batches after SDL insertion. LiveControl
        // polls both its FIFO and retained wake pipe, even while the guest runs.
        // Keep a bounded pump for window/lifecycle events without callbacks.
        const bool poll_control = !jit_control_input && state_->native_control &&
            state_->native_control->supports_completion_wake();
        const auto service_period = std::chrono::milliseconds { jit_control_input ? 4 : 16 };
        auto service_deadline = std::chrono::steady_clock::now();
        auto control_deadline = service_deadline;
        for (;;) {
            std::deque<std::function<void()>> tasks;
            std::uint64_t observed;
            {
                std::lock_guard lock { state_->mutex };
                observed = state_->owner_generation;
                tasks.swap(state_->tasks);
            }
            for (auto& task : tasks)
                task();
            bool failed;
            std::size_t control_capacity;
            {
                std::lock_guard lock { state_->mutex };
                failed = bool(state_->ui_error);
                // Only the owner appends. A concurrent guest drain can
                // only increase the available space after this snapshot.
                control_capacity = jit_control_input
                    ? max_queued_commands - std::min(max_queued_commands, state_->commands.size())
                    : std::numeric_limits<std::size_t>::max();
            }
            if (!failed) {
                try {
                    if (external_stop() && !external_stop_forwarded) {
                        external_stop_forwarded = true;
                        state_->stopping.store(true);
                        state_->wake_guest();
                    }
                    if (state_->display)
                        state_->display->collect();
                    if (state_->control && control_capacity &&
                        (state_->control_input_pending.exchange(false, std::memory_order_acq_rel) ||
                            std::chrono::steady_clock::now() >= control_deadline)) {
                        const bool busy = state_->control->collect(control_capacity);
                        control_deadline = std::chrono::steady_clock::now() +
                            std::chrono::milliseconds { busy ? 1 : 12 };
                    }
                } catch (...) {
                    {
                        std::lock_guard lock { state_->mutex };
                        state_->ui_error = std::current_exception();
                    }
                    state_->stopping.store(true);
                    state_->wake_guest();
                }
            }
            // Activity keeps its independent absolute cadence. Only an
            // actual Guest wait can transfer that wait to the native owner.
            const auto now = std::chrono::steady_clock::now();
            if (service_deadline <= now)
                service_deadline += service_period * ((now - service_deadline) / service_period + 1);
            std::unique_lock lock { state_->mutex };
            if (state_->done && state_->tasks.empty()) {
                state_->active.store(false);
                break;
            }
            auto deadline = service_deadline;
            // A busy control channel still gets its 1 ms follow-up. A full
            // mailbox is rearmed by Control::poll when the guest drains it.
            if (jit_control_input && !failed && state_->control && !state_->closed &&
                state_->commands.size() < max_queued_commands)
                deadline = std::min(deadline, control_deadline);
            auto native_wait = poll_control && !failed && !state_->closed
                ? NativeWait::Control : NativeWait::None;
            if (!failed && state_->guest_waiting && !state_->pending_locked()
                && state_->event_generation_atomic == state_->guest_wait_generation
                && !state_->stopping.load() && state_->running_atomic
                && state_->guest_wait_deadline > now) {
                deadline = state_->guest_wait_deadline;
                const auto fallback_deadline = now + service_period;
                if (state_->native_control && !state_->closed) {
                    deadline = std::min(deadline, control_deadline);
                    // SDL and FIFO are separate physical sources. Keep their
                    // original bounded mixed-source probe even for an
                    // unbounded Guest deadline; neither wake hides the other.
                    deadline = std::min(deadline, fallback_deadline);
                    if (state_->native_control->supports_completion_wake())
                        native_wait = NativeWait::Control;
                } else if (state_->native_display->supports_completion_wake()) {
                    native_wait = NativeWait::Display;
                } else {
                    deadline = std::min(deadline, fallback_deadline);
                }
            }
            const auto changed = [&] {
                return state_->done || !state_->tasks.empty() || state_->owner_generation != observed ||
                    (!failed && state_->control &&
                        (!jit_control_input || state_->commands.size() < max_queued_commands) &&
                        state_->control_input_pending.load(std::memory_order_acquire));
            };
            if (native_wait == NativeWait::None || changed()) {
                state_->owner_sleeping = true;
                state_->owner_changed.wait_until(lock, deadline, changed);
                state_->owner_sleeping = false;
                continue;
            }
            state_->owner_wait = native_wait;
            if (native_wait == NativeWait::Display)
                state_->display_wait_unflushed = true;
            lock.unlock();
            try {
                const auto timeout = deadline == std::chrono::steady_clock::time_point::max()
                    ? std::chrono::nanoseconds::max()
                    : std::max(std::chrono::nanoseconds::zero(),
                        std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - std::chrono::steady_clock::now()));
                if (native_wait == NativeWait::Display)
                    static_cast<void>(state_->native_display->wait_for_event(timeout));
                else
                    state_->native_control->wait_for(timeout);
            } catch (...) {
                {
                    std::lock_guard error_lock { state_->mutex };
                    state_->ui_error = std::current_exception();
                }
                state_->stopping.store(true);
                state_->wake_guest();
            }
            if (native_wait == NativeWait::Control)
                control_deadline = std::chrono::steady_clock::now();
            lock.lock();
            state_->owner_wait = NativeWait::None;

        }
        guest.join();
        std::exception_ptr error;
        {
            std::lock_guard lock { state_->mutex };
            error = state_->guest_error ? state_->guest_error : state_->ui_error;
        }
        if (error)
            std::rethrow_exception(error);
    }
};
} // namespace ilemu
