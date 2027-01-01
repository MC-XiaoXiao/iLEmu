// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Adapt guest IOHIDEventSystem calls to emulator input services.

#include "kernel/hid_event_system_hle.hpp"
#include "hid_event_transaction.hpp"
#include "hid_service_delivery.hpp"
#include "hid_switch_query.hpp"
#include "kernel/kernel_iokit_hid.hpp"

#include "foundation/cpu.hpp"
#include "foundation/output.hpp"
#include "foundation/userland_hle.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "kernel/ringer_switch_state.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <mutex>
#include <string>
#include <utility>

namespace ilemu {
namespace {
    // The legacy session callback consumes motion axes for the whole hand.
    // Compare common fingers so adding or lifting one cannot move the hand
    // by the distance between two unrelated fingers.
    HidEventTransaction::HandMotion hand_motion(
        const std::vector<HidEventQueue::Contact>& previous,
        const std::vector<HidEventQueue::Contact>& current)
    {
        HidEventTransaction::HandMotion motion;
        auto& delta = motion.translation;
        unsigned count = 0;
        for (const auto& contact : current) {
            if (contact.changed && contact.input.phase == TouchPhase::Down)
                continue;
            const auto prior = std::ranges::find(previous, contact.identity,
                &HidEventQueue::Contact::identity);
            if (prior == previous.end() || prior->input.phase == TouchPhase::Up ||
                prior->input.phase == TouchPhase::Cancel)
                continue;
            if (previous.size() == 1 && current.size() == 1) {
                // The legacy session reports translation in whole display
                // points. Quantize the endpoints so that fractions of a point
                // accumulate across samples instead of vanishing on each move.
                delta[0] = std::round(contact.input.x) - std::round(prior->input.x);
                delta[1] = std::round(contact.input.y) - std::round(prior->input.y);
            } else {
                delta[0] += contact.input.x - prior->input.x;
                delta[1] += contact.input.y - prior->input.y;
            }
            ++count;
        }
        if (count != 0) {
            delta[0] /= static_cast<float>(count);
            delta[1] /= static_cast<float>(count);
        }

        // Only a continuing pair can establish separation and rotation.
        // A new or lifted finger changes the centroid without a pinch.
        if (count != 2 || previous.size() != 2 || current.size() != 2 ||
            current[0].identity != previous[0].identity ||
            current[1].identity != previous[1].identity ||
            current[0].input.phase != TouchPhase::Move ||
            current[1].input.phase != TouchPhase::Move)
            return motion;

        const auto x = current[1].input.x - current[0].input.x;
        const auto y = current[1].input.y - current[0].input.y;
        const auto old_x = previous[1].input.x - previous[0].input.x;
        const auto old_y = previous[1].input.y - previous[0].input.y;
        const auto distance = std::hypot(x, y);
        const auto prior = std::hypot(old_x, old_y);
        if (!(distance > 0 && prior > 0))
            return motion;
        // MultitouchHID reports display points and radians. Its relative
        // rotation is the tangential displacement divided by the new span.
        const auto separation = distance - prior;
        const auto rotation = (old_x * y - old_y * x) / (distance * distance);
        if ((separation != 0 || rotation != 0) &&
            std::isfinite(separation) && std::isfinite(rotation)) {
            motion.polar = HidEventTransaction::HandMotion::Polar {
                { distance, std::atan2(y, x) }, { separation, rotation } };
        }
        return motion;
    }
} // namespace

HidEventSystemHle::HidEventSystemHle(UserlandHleRegistry& registry,
    std::function<bool()> ringer_switch_active)
    : registry_ { registry }
{
    register_hid_switch_queries(registry_, std::move(ringer_switch_active));
    HidServiceDelivery::register_functions(registry_);
    registry_.register_function(
        "/IOKit", "_IOHIDEventSystemOpen", [this](UserlandHleCall& call) {
            HidEventQueue::Consumer consumer { call.process_id(),
                call.cpu().processor_id(), call.argument(0) };
            const auto refcon = call.argument(3);
            consumer.keyboard_events =
                call.symbol_address("_IOHIDEventCreateKeyboardEvent")
                    .has_value();
            call.resume_original_persistently([this, consumer, refcon](
                                                  UserlandHleCall& completed) mutable {
                // Opening the event system establishes the hardware event
                // consumer even when its callback is installed later.
                // Native dispatch owns callback and client routing.
                if (!state_ || completed.argument(0) == 0U ||
                    !state_->user_interface_geometry.valid())
                    return;
                const bool dispatch = completed.symbol_address(
                    HidServiceDelivery::system_dispatch).has_value();
                const bool session_callback = completed.symbol_address(
                    "___IOHIDEventSystemEventCallback").has_value();
                if ((!dispatch && !session_callback) ||
                    !completed.symbol_address("_CFRelease"))
                    return;
                // Both native dispatch and the older session callback route
                // keyboard and digitizer events through the firmware.
                consumer.digitizer_events =
                    completed.symbol_address("_IOHIDEventCreateDigitizerEvent") &&
                    completed.symbol_address(
                        "_IOHIDEventCreateDigitizerFingerEvent") &&
                    completed.symbol_address("_IOHIDEventAppendEvent") &&
                    (dispatch || completed.symbol_address(
                        "_IOHIDEventCreateTranslationEvent"));
                consumer.client_delivery = dispatch && completed.symbol_address(
                    "_IOHIDEventSystemConnectionDispatchEvent")
                    ? HidEventQueue::ClientDelivery::NativeQueues
                    : HidEventQueue::ClientDelivery::Callback;
                if (session_callback && consumer.client_delivery ==
                        HidEventQueue::ClientDelivery::Callback)
                    consumer.session_refcon = refcon;
                verified_ambient_lux_.reset();
                consumer_process_ = consumer.process;
                consumer_processor_ = consumer.processor;
                state_->hid_event_queue.open(consumer);
                previous_contacts_.clear();
                if (consumer.digitizer_events)
                    completed.output().line(
                        std::string { "[loader] HID digitizer transport=" } +
                        (dispatch ? "native-dispatch" : "session-callback") +
                        " clients=" +
                        (consumer.client_delivery ==
                                    HidEventQueue::ClientDelivery::NativeQueues
                                ? "native-queues"
                                : "callback") +
                        " pid=" + std::to_string(consumer.process));
                accelerometer_.stop();
                if (completed.symbol_address(
                        "_IOHIDEventCreateAccelerometerEvent") &&
                    completed.symbol_address("_IOHIDEventCreate") &&
                    completed.symbol_address("_IOHIDEventSetFloatValue"))
                    accelerometer_.start(state_->clock.now());
                const auto ambient_light_constructor =
                    state_->darwin_version == DarwinGeneration::IphoneOs1
                    ? "_IOHIDEventCreateAmbientLightSensorEvent"
                    : "_IOHIDEventCreate";
                if (completed.symbol_address(ambient_light_constructor)) {
                    state_->ambient_light_input.open(state_->clock.now());
                }
                state_->note_kernel_event_transition();
            });
        });
    registry_.register_function(
        "/IOKit", "_IOHIDEventSystemClose", [this](UserlandHleCall& call) {
            reset(call.process_id());
            call.resume_original_persistently();
        });
    registry_.register_function("/IOKit", "_IOHIDEventSystemClientCreate",
        [this](UserlandHleCall& call) {
            const auto process = call.process_id();
            call.resume_original_persistently(
                [this, process](UserlandHleCall& completed) {
                    const auto client = completed.argument(0);
                    if (client == 0U)
                        return;
                    EventSystemClient event_client;
                    event_client.process = process;
                    event_client.client = client;
                    event_clients_.insert_or_assign(
                        client, std::move(event_client));
                });
        });
    registry_.register_function("/IOKit",
        "_IOHIDEventSystemClientScheduleWithRunLoop",
        [this](UserlandHleCall& call) {
            const auto client = call.argument(0);
            if (const auto registered = event_clients_.find(client);
                registered != event_clients_.end()) {
                registered->second.processor = call.cpu().processor_id();
                refresh_event_client(client);
            }
            call.resume_original_persistently();
        });
    registry_.register_function("/IOKit",
        "_IOHIDEventSystemClientRegisterEventCallback",
        [this](UserlandHleCall& call) {
            const auto client = call.argument(0);
            if (const auto registered = event_clients_.find(client);
                registered != event_clients_.end()) {
                registered->second.callback = call.argument(1);
                registered->second.target = call.argument(2);
                registered->second.refcon = call.argument(3);
                refresh_event_client(client);
            }
            call.resume_original_persistently();
        });
    registry_.register_function("/IOKit",
        "_IOHIDEventSystemClientUnregisterEventCallback",
        [this](UserlandHleCall& call) {
            const auto client = call.argument(0);
            if (const auto registered = event_clients_.find(client);
                registered != event_clients_.end()) {
                registered->second.callback = 0U;
                registered->second.target = 0U;
                registered->second.refcon = 0U;
                refresh_event_client(client);
            }
            call.resume_original_persistently();
        });
    registry_.register_function("/IOKit",
        "_IOHIDEventSystemClientUnscheduleWithRunLoop",
        [this](UserlandHleCall& call) {
            const auto client = call.argument(0);
            if (const auto registered = event_clients_.find(client);
                registered != event_clients_.end()) {
                registered->second.processor.reset();
                refresh_event_client(client);
            }
            call.resume_original_persistently();
        });
    const auto set_matching = [this](UserlandHleCall& call) {
        const auto client = call.argument(0);
        if (const auto registered = event_clients_.find(client);
            registered != event_clients_.end()) {
            // The shared host observer stream currently represents the
            // digitizer service. A non-null matching object opts this client
            // into that stream; both single and multiple APIs share it.
            registered->second.digitizer_matching = call.argument(1) != 0U;
            refresh_event_client(client);
        }
        call.resume_original_persistently();
    };
    registry_.register_function(
        "/IOKit", "_IOHIDEventSystemClientSetMatching", set_matching);
    registry_.register_function(
        "/IOKit", "_IOHIDEventSystemClientSetMatchingMultiple", set_matching);
    for (const auto symbol : { "_IOHIDEventCreateDigitizerEvent",
             "_IOHIDEventCreateDigitizerFingerEvent",
             "_IOHIDEventCreateKeyboardEvent", "_IOHIDEventAppendEvent",
             HidServiceDelivery::system_dispatch,
            "___IOHIDEventSystemEventCallback",
            "_IOHIDEventCreateAccelerometerEvent", "_IOHIDEventCreate",
            "_IOHIDEventSetFloatValue", "_IOHIDEventCreateData",
            "_IOHIDEventCreateAmbientLightSensorEvent",
            "_IOHIDEventSetSenderID", "_IOHIDEventCreateTranslationEvent",
            "_IOHIDEventCreatePolarOrientationEvent",
            "_IOHIDEventSystemCopyService", "___IOHIDServiceEventCallback",
            "_IOHIDEventSystemConnectionDispatchEvent" }) {
        registry_.register_guest_function("/IOKit", symbol);
    }
    registry_.register_guest_function("/CoreFoundation", "_CFRelease");
    registry_.register_guest_function("/CoreFoundation", "_CFNumberCreate");
    registry_.register_guest_function("/CoreFoundation", "_CFDataGetLength");
    registry_.register_guest_function("/CoreFoundation", "_CFDataGetBytePtr");
}

void HidEventSystemHle::set_shared_state(
    std::shared_ptr<KernelSharedState> state)
{
    ambient_schedule_.reset();
    state_ = std::move(state);
}

bool HidEventSystemHle::enqueue_touch(const TouchInput& input,
    std::optional<std::uint64_t> timestamp, std::uint64_t* input_sequence)
{
    if (!state_)
        return false;
    auto sanitized = input;
    sanitized.x = std::isfinite(input.x) ? input.x : 0.0F;
    sanitized.y = std::isfinite(input.y) ? input.y : 0.0F;
    std::lock_guard lock { state_->mach_mutex };
    const auto sequence = state_->allocate_physical_input_sequence_locked();
    if (input_sequence)
        *input_sequence = sequence;
    std::size_t contact_count = 0;
    const auto now = std::chrono::steady_clock::now();
    const auto sampled = std::min(input.host_sample_time.value_or(now), now);
    const auto queued = state_->hid_event_queue.enqueue(
        { sanitized, timestamp ? *timestamp : state_->clock.now(), sequence, {}, sampled },
        &contact_count);
    // Additional fingers belong to the same physical launch gesture.
    if (queued && contact_count == 1) {
        if (input.phase == TouchPhase::Down) {
            state_->pending_application_launch_touch_sequence = sequence;
            state_->pending_application_launch_touch_until = sampled + std::chrono::milliseconds { 1500 };
            state_->pending_application_launch_incarnation_boundary =
                state_->next_process_incarnation;
        } else if (input.phase == TouchPhase::Cancel)
            state_->pending_application_launch_touch_sequence.reset();
    }
    return queued;
}

bool HidEventSystemHle::enqueue_ringer_switch(bool active)
{
    if (!state_)
        return false;
    const HidEventQueue::KeyboardInput input { ringer_switch_hid_usage_page,
        ringer_switch_hid_usage, active };
    std::lock_guard lock { state_->mach_mutex };
    return state_->hid_event_queue.enqueue({ input, state_->clock.now(),
        state_->allocate_physical_input_sequence_locked() });
}

void HidEventSystemHle::reset(std::uint32_t process)
{
    if (state_) {
        const auto owner = state_->hid_event_queue.consumer();
        if (owner && owner->process == process)
            state_->ambient_light_input.close();
        state_->hid_event_queue.close(process);
    }
    std::erase_if(event_clients_, [process](const auto& entry) {
        return entry.second.process == process;
    });
    verified_ambient_lux_.reset();
    consumer_process_ = 0U;
    delivering_processors_.clear();
    if (interactive_counter_ && !interactive_processors_.empty())
        interactive_counter_->fetch_sub(interactive_processors_.size(), std::memory_order_release);
    interactive_processors_.clear();
    previous_contacts_.clear();
    accelerometer_.stop();
    if (state_)
        state_->note_kernel_event_transition();
}

void HidEventSystemHle::refresh_event_client(std::uint32_t client)
{
    const auto registered = event_clients_.find(client);
    if (registered == event_clients_.end() || !state_)
        return;
    const auto& event_client = registered->second;
    if (!event_client.processor || event_client.callback == 0U ||
        !event_client.digitizer_matching) {
        state_->hid_event_queue.unobserve(
            event_client.process, event_client.client);
        state_->note_kernel_event_transition();
        return;
    }
    state_->hid_event_queue.observe(
        HidEventQueue::Observer { event_client.process, *event_client.processor,
            event_client.client, event_client.callback, event_client.target,
            event_client.refcon, true });
    state_->note_kernel_event_transition();
}

bool HidEventSystemHle::is_event_consumer(
    std::uint32_t process, std::size_t processor) const
{
    return state_ && state_->hid_event_queue.is_receiver(process, processor);
}

std::optional<std::uint64_t> HidEventSystemHle::sensor_deadline() const
{
    const auto motion = accelerometer_.next_deadline();
    if (!state_)
        return motion;
    // Sample epochs before taking the sensor lock. Configuration publishes
    // schedule_generation, while a successful sample publishes a kernel
    // event. An unarmed sensor cannot sample until the schedule changes.
    const auto schedule = state_->ambient_light_input.schedule_generation();
    if (ambient_schedule_ != schedule || (ambient_deadline_ &&
            ambient_events_ != state_->kernel_event_generation_snapshot())) {
        ambient_events_ = state_->kernel_event_generation_snapshot();
        ambient_deadline_ = state_->ambient_light_input.next_deadline();
        ambient_schedule_ = schedule;
    }
    return ambient_deadline_ && (!motion || *ambient_deadline_ < *motion)
        ? ambient_deadline_ : motion;
}

bool HidEventSystemHle::has_pending_or_consumer(std::uint32_t process, std::size_t processor) const
{
    return state_ && (state_->hid_event_queue.has_pending_events() ||
        (consumer_process_ == process && consumer_processor_ == processor));
}

bool HidEventSystemHle::pending_event_ready(
    std::uint32_t process, std::size_t processor, std::uint64_t now) const
{
    if (!state_ || delivering_processors_.contains(processor))
        return false;
    // The scheduler checks every parked Mach receiver. An empty queue
    // needs no receiver lookup, but a sensor deadline can still be due.
    if (state_->hid_event_queue.has_pending_events() &&
        state_->hid_event_queue.has_pending(process, processor))
        return true;
    if (consumer_process_ != process || consumer_processor_ != processor)
        return false;
    const auto deadline = next_sample_deadline();
    if (!deadline || now < *deadline)
        return false;
    const auto consumer = state_->hid_event_queue.consumer();
    return consumer && consumer->process == process &&
           consumer->processor == processor;
}

void HidEventSystemHle::begin_interactive(std::size_t processor)
{
    if (interactive_processors_.insert(processor).second && interactive_counter_)
        interactive_counter_->fetch_add(1, std::memory_order_release);
}

void HidEventSystemHle::finish_interactive(std::size_t processor)
{
    if (interactive_processors_.erase(processor) && interactive_counter_)
        interactive_counter_->fetch_sub(1, std::memory_order_release);
}

void HidEventSystemHle::visit_interactive_processors(std::uint32_t process,
    const std::function<void(std::size_t)>& visitor) const
{
    if (!state_)
        return;
    for (const auto processor : delivering_processors_) {
        // A physical event must not wait behind an in-flight periodic sensor
        // callback. Finish that dependency with the same input preference.
        if (interactive_processors_.contains(processor) ||
            state_->hid_event_queue.has_pending(process, processor))
            visitor(processor);
    }
}

bool HidEventSystemHle::can_retry_receive(const Cpu& cpu)
{
    const auto& registers = cpu.registers();
    return static_cast<std::int32_t>(registers[12]) == -31 &&
        registers[2] == 0U && (registers[1] & 2U) != 0U;
}

bool HidEventSystemHle::prepare_pending_event(AddressSpace& memory,
    Cpu& cpu, std::uint32_t process, std::uint32_t svc_immediate)
{
    const auto processor = cpu.processor_id();
    if (!state_ || svc_immediate != 0x80U || !can_retry_receive(cpu) ||
        delivering_processors_.contains(processor))
        return false;
    if (!state_->hid_event_queue.has_pending_events()) {
        if (consumer_process_ != process || consumer_processor_ != processor)
            return false;
        const auto deadline = next_sample_deadline();
        if (!deadline || *deadline > state_->clock.now())
            return false;
    }
    const auto sender_for = [this](const HidEventQueue::Event& event) {
        std::lock_guard lock { state_->mach_mutex };
        if (std::holds_alternative<HidEventQueue::AmbientLight>(event.input))
            return state_->ambient_light_hid_service;
        if (state_->button_hid_service &&
            std::holds_alternative<HidEventQueue::KeyboardInput>(event.input))
            return state_->button_hid_service;
        return state_->multitouch_hid_service;
    };
    if (auto observed =
            state_->hid_event_queue.take_observer(process, processor)) {
        delivering_processors_.insert(processor);
        begin_interactive(processor);
        const auto sender = sender_for(observed->event);
        const auto queued =
            HidEventTransaction::enqueue(registry_, observed->observer,
                std::move(observed->event), state_->user_interface_geometry,
                state_->darwin_version, sender,
                [this, process, processor](bool, HidEventQueue::Event&) {
                    delivering_processors_.erase(processor);
                    finish_interactive(processor);
                    if (state_) {
                        state_->note_kernel_event_transition();
                        state_->hid_event_queue.redrive_pending(process, processor);
                    }
                });
        if (!queued) {
            delivering_processors_.erase(processor);
            finish_interactive(processor);
        }
        return queued;
    }
    if (consumer_process_ != process || consumer_processor_ != processor)
        return false;
    const auto consumer = state_->hid_event_queue.consumer();
    // An earlier opener may still be a digitizer observer. Only the
    // current hardware consumer may advance sample clocks or run its callback.
    if (!consumer || consumer->process != process || consumer->processor != processor)
        return false;
    auto event = state_->hid_event_queue.take(process, processor);
    std::optional<std::uint32_t> sampled_lux;
    if (!event) {
        auto lux = state_->sensors->ambient_light();
        if (state_->darwin_version >= DarwinGeneration::IphoneOs1 &&
            state_->darwin_version <= DarwinGeneration::Ios6) {
            // Model a dimly lit room at the low end. The firmware still
            // controls manual brightness, automatic fades and display power.
            constexpr std::uint32_t minimum_lux = 50U;
            lux = std::max(lux, minimum_lux);
        }
        event = state_->ambient_light_input.sample(state_->clock.now(), lux);
        if (event)
            state_->note_kernel_event_transition();
        // Native sessions run the guest constructor and serializer on every
        // sample, including repeated values. Only the JIT can reuse a report.
        if (event && registry_.routine_policy() ==
                UserlandHleRegistry::RoutinePolicy::AllowHostAcceleration) {
            sampled_lux = std::get<HidEventQueue::AmbientLight>(event->input).lux;
            // Let the firmware serialize each new reading first. Only reuse
            // the wire format it demonstrated for this open event system.
            if (verified_ambient_lux_ == sampled_lux) {
                const auto report = kernel_iokit::hid::legacy_ambient_light_report(
                    event->timestamp, *sampled_lux);
                kernel_iokit::hid::enqueue_event_report(memory, *state_,
                    process, state_->ambient_light_hid_service, report);
                // Keep the current mach_msg receive in place. The HID queue's
                // notification already wakes its native consumer.
                return false;
            }
        }
    }
    if (!event) {
        const auto previous_deadline = accelerometer_.next_deadline();
        const auto now = state_->clock.now();
        if (previous_deadline && now >= *previous_deadline) {
            DisplayOrientation orientation;
            {
                std::lock_guard lock { state_->mach_mutex };
                orientation = state_->system_interface_orientation.value_or(
                    DisplayOrientation::Portrait);
            }
            // Poll at full rate, but send each hardware timestamp to the
            // guest only once. Virtual gravity keeps its periodic cadence.
            event = accelerometer_.sample(now, state_->sensors.get(), orientation,
                /*fresh_only=*/true);
        }
        // An available sensor can lack a fresh reading. Its next deadline
        // still advances and the scheduler must retire the old wakeup.
        if (accelerometer_.next_deadline() != previous_deadline)
            state_->note_kernel_event_transition();
    }
    if (!event)
        return false;
    const bool track_touch_handoff =
        consumer->client_delivery == HidEventQueue::ClientDelivery::NativeQueues &&
        std::holds_alternative<TouchInput>(event->input);
    const auto motion = track_touch_handoff ? HidEventTransaction::HandMotion { }
        : hand_motion(previous_contacts_, event->contacts);
    delivering_processors_.insert(processor);
    const bool ambient =
        std::holds_alternative<HidEventQueue::AmbientLight>(event->input);
    if (!std::holds_alternative<HidEventQueue::Acceleration>(event->input) &&
        !ambient)
        begin_interactive(processor);
    HidEventTransaction::ReportDelivery deliver_report;
    if (ambient) {
        deliver_report =
            [this, process, processor, sampled_lux, timestamp = event->timestamp](
                UserlandHleCall& call, std::span<const std::byte> data) {
                if (sampled_lux && process == consumer_process_ &&
                    processor == consumer_processor_) {
                    const auto expected =
                        kernel_iokit::hid::legacy_ambient_light_report(
                            timestamp, *sampled_lux);
                    verified_ambient_lux_ = std::ranges::equal(data, expected)
                        ? sampled_lux : std::nullopt;
                }
                kernel_iokit::hid::enqueue_event_report(call.memory(), *state_,
                    process, state_->ambient_light_hid_service, data);
            };
    }
    const auto queued = HidEventTransaction::enqueue(
        registry_, *consumer, *event, state_->user_interface_geometry,
        state_->darwin_version, sender_for(*event),
        motion,
        [this, processor, process, track_touch_handoff](
            bool delivered, HidEventQueue::Event& completed) {
            delivering_processors_.erase(processor);
            finish_interactive(processor);
            if (state_) {
                if (track_touch_handoff) {
                    state_->hid_event_queue.note_native_touch_handoff(
                        process, processor, completed, delivered);
                } else if (delivered && !completed.contacts.empty()) {
                    previous_contacts_ = std::move(completed.contacts);
                }
                state_->note_kernel_event_transition();
                // A report queued during the callback becomes ready now.
                state_->hid_event_queue.redrive_pending(process, processor);
            }
        },
        std::move(deliver_report));
    if (!queued) {
        if (track_touch_handoff) {
            state_->hid_event_queue.note_native_touch_handoff(
                process, processor, *event, false);
        }
        delivering_processors_.erase(processor);
        finish_interactive(processor);
    }
    return queued;
}

} // namespace ilemu
