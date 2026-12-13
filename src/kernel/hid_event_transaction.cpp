// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Construct and dispatch firmware-owned HID objects on their consumer thread.

#include "hid_event_transaction.hpp"
#include "hid_service_delivery.hpp"

#include "foundation/address_space.hpp"
#include "foundation/cpu.hpp"
#include "foundation/darwin_version.hpp"
#include "foundation/performance.hpp"
#include "foundation/userland_hle.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <memory>
#include <string_view>
#include <utility>

namespace ilemu {
namespace {

    // Darwin's ARM32 C ABI packs the uint64 timestamp into r1/r2 and
    // passes CGFloat coordinates as float words on the stack. The firmware
    // owns the event layout, collection metadata and reference counting.
    struct Arm32DigitizerEventProfile {
        static constexpr std::uint32_t hand = 3U;
        static constexpr std::uint32_t range_changed = 1U;
        static constexpr std::uint32_t touch_changed = 2U;
        static constexpr std::uint32_t position_changed = 4U;
        static constexpr std::uint32_t identity_changed = 0x20U;
        static constexpr std::uint32_t cancelled = 0x80U;
        // Grape digitizer origin qualifiers consumed by native edge
        // recognizers.
        static constexpr std::uint32_t edge_tip = 0x800U;
        static constexpr std::uint32_t corner = 0x1000U;
        static constexpr float edge_extent = 10.0F;
        // Contacts originate on the built-in display, not an indirect pad.
        static constexpr std::uint32_t display_integrated = 0x80000U;
        // IOHIDEventService marks the parent explicitly. The userland
        // IOHIDEventAppendEvent API does not set its Collection option.
        static constexpr std::uint32_t collection_option = 1U << 1U;
        static constexpr std::uint32_t stack_scratch_bytes = 64U;
    };

    constexpr auto create_digitizer = "_IOHIDEventCreateDigitizerEvent";
    constexpr auto create_finger = "_IOHIDEventCreateDigitizerFingerEvent";
    constexpr auto create_keyboard = "_IOHIDEventCreateKeyboardEvent";
    constexpr auto create_polar = "_IOHIDEventCreatePolarOrientationEvent";
    constexpr auto create_translation = "_IOHIDEventCreateTranslationEvent";
    // Native dispatch consumes normalized contacts. The session callback
    // consumes display coordinates and motion children, then performs its
    // own hit testing and GraphicsServices record construction.
    enum class DigitizerReport { Normalized, DisplayWithMotion };
    struct Arm32AccelerationEventAbi {
        static constexpr std::uint32_t type = 13U;
        static constexpr std::uint32_t first_axis = type << 16U;
        static constexpr std::size_t axis_count = 3U;
    };

    struct Arm32AmbientLightEventAbi {
        static constexpr std::uint32_t type = 12U;
        static constexpr std::uint32_t illuminance = type << 16U;
    };

    constexpr auto create_event = "_IOHIDEventCreate";
    constexpr auto create_legacy_ambient_light =
        "_IOHIDEventCreateAmbientLightSensorEvent";
    constexpr auto create_legacy_acceleration =
        "_IOHIDEventCreateAccelerometerEvent";
    constexpr auto set_float = "_IOHIDEventSetFloatValue";
    constexpr auto dispatch_event = "__IOHIDEventSystemDispatchEvent";
    constexpr auto session_callback = "___IOHIDEventSystemEventCallback";
    constexpr auto dispatch_service = HidServiceDelivery::legacy_callback;
    constexpr auto copy_service = "_IOHIDEventSystemCopyService";
    constexpr auto create_number = "_CFNumberCreate";

    bool is_touching(const TouchInput& input)
    {
        return input.phase == TouchPhase::Down || input.phase == TouchPhase::Move;
    }

    // The ordinary deferred path and hid_digitizer.S use identical Darwin
    // arguments. Only the guest batch needs the final interworking pointer.
    struct FactoryFrame {
        std::array<std::uint32_t, 12> stack {};
        std::array<std::uint32_t, 4> registers {};
        std::uint32_t target {};
    };
    static_assert(sizeof(FactoryFrame) == 17 * sizeof(std::uint32_t));

    void prepare_factory(UserlandHleCall& call, const FactoryFrame& frame,
        std::uint32_t scratch_bytes, std::size_t stack_words)
    {
        auto& r = call.cpu().registers();
        std::copy(frame.registers.begin(), frame.registers.end(), r.begin());
        r[13] -= scratch_bytes;
        static_cast<void>(call.memory().copy_in(r[13],
            std::as_bytes(std::span { frame.stack }.first(stack_words))));
    }

    FactoryFrame digitizer_frame(
        const HidEventQueue::Event& event, float width, float height,
        const HidEventQueue::Contact* finger, bool collection_contact_changes,
        DarwinVersion digitizer_abi, DigitizerReport report)
    {
        const auto& touch =
            finger ? finger->input : std::get<TouchInput>(event.input);
        auto active = is_touching(touch);
        auto position_x = touch.x;
        auto position_y = touch.y;
        using Profile = Arm32DigitizerEventProfile;
        // Firmware starting with iOS 7 reads edge information on the hand.
        // iOS 10 BackBoard also needs it on individual finger events.
        const auto edge_abi =
            finger ? DarwinGeneration::Ios10 : DarwinGeneration::Ios7;
        // The iOS 6 native dispatcher expects lifecycle bits on the fingers.
        const bool lifecycle = finger || collection_contact_changes ||
            digitizer_abi < DarwinGeneration::Ios6 ||
            digitizer_abi >= DarwinGeneration::Ios7;
        const auto contact_mask = [&](TouchPhase phase,
                                      const std::array<float, 2>& origin) {
            auto mask = Profile::position_changed;
            if (lifecycle) {
                if (phase != TouchPhase::Move)
                    mask |= Profile::range_changed | Profile::touch_changed;
                if (phase == TouchPhase::Down)
                    mask |= Profile::identity_changed;
                if (phase == TouchPhase::Cancel)
                    mask |= Profile::cancelled;
            }
            if (digitizer_abi >= edge_abi) {
                const bool horizontal_edge =
                    origin[0] < Profile::edge_extent ||
                    origin[0] >= width - Profile::edge_extent;
                const bool vertical_edge =
                    origin[1] < Profile::edge_extent ||
                    origin[1] >= height - Profile::edge_extent;
                if (horizontal_edge && vertical_edge)
                    mask |= Profile::corner;
                else if (horizontal_edge || vertical_edge)
                    mask |= Profile::edge_tip;
            }
            return mask;
        };
        std::uint32_t mask = 0U;
        if (finger) {
            if (finger->changed)
                mask = contact_mask(touch.phase, finger->origin);
        } else {
            // The hand is still touching if one finger leaves while others
            // stay. Use the centroid of the remaining contacts as its center.
            float sum_x = 0.0F;
            float sum_y = 0.0F;
            unsigned active_count = 0U;
            for (const auto& contact : event.contacts) {
                if (contact.changed)
                    mask |= contact_mask(contact.input.phase, contact.origin);
                if (!is_touching(contact.input))
                    continue;
                sum_x += contact.input.x;
                sum_y += contact.input.y;
                ++active_count;
            }
            active = active_count != 0U;
            if (active) {
                position_x = sum_x / static_cast<float>(active_count);
                position_y = sum_y / static_cast<float>(active_count);
                // A cancellation on the hand applies to the whole contact
                // group. Keep a partial cancellation on its finger event.
                mask &= ~Profile::cancelled;
            }
        }
        FactoryFrame frame;
        auto& r = frame.registers;
        r[0] = 0U;
        r[1] = static_cast<std::uint32_t>(event.timestamp);
        r[2] = static_cast<std::uint32_t>(event.timestamp >> 32U);
        r[3] = finger ? finger->index : Profile::hand;
        const auto display_coordinates =
            report == DigitizerReport::DisplayWithMotion;
        const auto x = std::bit_cast<std::uint32_t>(
            display_coordinates ? position_x : position_x / width);
        const auto y = std::bit_cast<std::uint32_t>(
            display_coordinates ? position_y : position_y / height);
        const auto pressure =
            std::bit_cast<std::uint32_t>(active ? 1.0F : 0.0F);
        if (finger) {
            // The native finger factory supplies the same quality orientation
            // and contact radius defaults as IOHIDFamily's finger reports.
            // Legacy GraphicsServices uses the finger identity as a reusable
            // path slot. Keep the monotonic contact lifetime inside the HID
            // queue and expose the slot for the duration of this contact.
            const auto identity = digitizer_abi <= DarwinGeneration::Ios4
                ? finger->index
                : finger->identity;
            frame.stack = {
                identity, mask, x, y, 0U, pressure, 0U,
                active ? 1U : 0U, active ? 1U : 0U,
                Profile::display_integrated };
            return frame;
        }
        frame.stack = { 1U, 1U, mask, 0U, x, y,
            0U, pressure, 0U, active ? 1U : 0U, active ? 1U : 0U,
            Profile::display_integrated | Profile::collection_option };
        return frame;
    }

    FactoryFrame axis_frame(std::uint64_t timestamp,
        const std::array<float, 2>& values, std::uint32_t options)
    {
        FactoryFrame frame;
        frame.registers = { 0U, static_cast<std::uint32_t>(timestamp),
            static_cast<std::uint32_t>(timestamp >> 32U),
            std::bit_cast<std::uint32_t>(values[0]) };
        frame.stack = { std::bit_cast<std::uint32_t>(values[1]), 0U, options };
        return frame;
    }

    class NativeEventTransaction
        : public std::enable_shared_from_this<NativeEventTransaction> {
    public:
        using Completion = HidEventTransaction::Completion;
        NativeEventTransaction(HidEventQueue::Event event, std::uint32_t system,
            DisplayGeometry geometry, DarwinVersion digitizer_abi,
            std::uint64_t sender_id, HidEventTransaction::HandMotion motion,
            Completion completion,
            HidEventTransaction::ReportDelivery report_delivery)
            : event_ { std::move(event) }
            , system_ { system }
            , geometry_ { geometry }
            , digitizer_abi_ { digitizer_abi }
            , sender_id_ { sender_id }
            , motion_ { motion }
            , completion_ { std::move(completion) }
            , report_delivery_ { std::move(report_delivery) }
            , step_ { std::holds_alternative<TouchInput>(event_.input)
                          ? Step::Hand
                      : std::holds_alternative<HidEventQueue::KeyboardInput>(
                            event_.input)
                          ? Step::Keyboard
                      : std::holds_alternative<HidEventQueue::AmbientLight>(
                            event_.input)
                          ? (digitizer_abi == DarwinGeneration::IphoneOs1
                                    ? Step::LegacyAmbientLight
                                    : Step::AmbientLight)
                          : Step::Accelerometer }
        {
        }
        NativeEventTransaction(HidEventQueue::Event event,
            HidEventQueue::Observer observer, DisplayGeometry geometry,
            DarwinVersion digitizer_abi, std::uint64_t sender_id,
            Completion completion)
            : event_ { std::move(event) }
            , observer_ { observer }
            , geometry_ { geometry }
            , digitizer_abi_ { digitizer_abi }
            , sender_id_ { sender_id }
            , completion_ { std::move(completion) }
            , step_ { Step::Hand }
        {
        }

        bool start(UserlandHleRegistry& registry, std::size_t processor,
            HidEventQueue::Event* rejected = nullptr)
        {
            if (step_ == Step::Accelerometer &&
                digitizer_abi_ == DarwinGeneration::IphoneOs1 &&
                registry.symbol_address(create_legacy_acceleration)) {
                step_ = Step::LegacyAccelerometer;
            }
            const auto sensor_constructor =
                step_ == Step::LegacyAmbientLight ? create_legacy_ambient_light
                : step_ == Step::LegacyAccelerometer
                    ? create_legacy_acceleration
                    : create_event;
            const auto queued = registry.queue_guest_function(
                step_ == Step::Hand       ? create_digitizer
                : step_ == Step::Keyboard ? create_keyboard
                                          : sensor_constructor,
                processor,
                [self = shared_from_this()](
                    UserlandHleCall& call) { self->setup(call); },
                [self = shared_from_this()](
                    UserlandHleCall& call) { self->complete(call); });
            if (!queued && rejected)
                *rejected = std::move(event_);
            return queued;
        }

    private:
        void record_handoff(UserlandHleCall& call) const
        {
            performance_counters().record_diagnostic_input_guest(
                event_.input_sequence, call.process_id(),
                static_cast<std::uint32_t>(call.cpu().processor_id()));
        }

        enum class Step {
            AmbientLight,
            LegacyAmbientLight,
            LegacyAccelerometer,
            SerializeReport,
            ReportLength,
            ReportBytes,
            ReleaseReport,
            Accelerometer,
            AccelerationAxis,
            Keyboard,
            Hand,
            Finger,
            Append,
            ReleaseFinger,
            Motion,
            AppendMotion,
            ReleaseMotion,
            SetSender,
            CreateSenderNumber,
            CopyService,
            ReleaseSenderNumber,
            CopyDispatchQueue,
            CreateDeliveryContext,
            EnqueueService,
            ReleaseDispatchQueue,
            DispatchService,
            ReleaseService,
            Dispatch,
            SessionCallback,
            Callback,
            AbortChild,
            ReleaseEvent
        };
        FactoryFrame digitizer(const HidEventQueue::Contact* finger) const
        {
            return digitizer_frame(event_, static_cast<float>(geometry_.width),
                static_cast<float>(geometry_.height), finger,
                observer_.has_value(), digitizer_abi_, report_);
        }

        std::size_t axis_count() const { return motion_.polar ? 3U : 1U; }

        FactoryFrame motion_axis(std::size_t index) const
        {
            if (index == 0)
                return axis_frame(event_.timestamp, motion_.translation, 0U);
            // Legacy polar reports carry absolute position first, then
            // relative motion. The options select absolute and relative axes.
            return index == 1
                ? axis_frame(event_.timestamp, motion_.polar->position, 5U)
                : axis_frame(event_.timestamp, motion_.polar->delta, 4U);
        }

#ifdef __ANDROID__
        bool setup_acceleration(UserlandHleCall& call,
            const HidEventQueue::Acceleration& sample) const
        {
            if (event_.input_sequence || !call.memory().supports_native_anywhere_search())
                return false;
            const bool use_callback = !call.symbol_address(dispatch_event);
            const auto create = call.guest_function_pointer(create_legacy_acceleration);
            const auto dispatch = call.guest_function_pointer(
                use_callback ? session_callback : dispatch_event);
            const auto release = call.guest_function_pointer("_CFRelease");
            if (!create || !dispatch || !release)
                return false;
            const std::array arguments {
                std::bit_cast<std::uint32_t>(sample.y),
                std::bit_cast<std::uint32_t>(sample.z), 0U,
                *create, *dispatch, *release, system_, static_cast<std::uint32_t>(use_callback)
            };
            static constexpr std::uint8_t code[] {
#include "hid_acceleration.inc"
            };
            // Six saved registers and four stack argument words.
            constexpr std::uint32_t frame_bytes = (6U + 4U) * 4U;
            return call.setup_deferred_arm_frontend(
                code, std::as_bytes(std::span { arguments }), frame_bytes);
        }

        bool setup_sensor_report(UserlandHleCall& call) const
        {
            if (!call.memory().supports_native_anywhere_search())
                return false;
            const auto create =
                call.guest_function_pointer(create_legacy_ambient_light);
            const auto serialize =
                call.guest_function_pointer("_IOHIDEventCreateData");
            const auto length = call.guest_function_pointer("_CFDataGetLength");
            const auto bytes = call.guest_function_pointer("_CFDataGetBytePtr");
            if (!create || !serialize || !length || !bytes)
                return false;
            const std::array targets { *create, *serialize, *length, *bytes };
            static constexpr std::uint8_t code[] {
#include "hid_sensor_report.inc"
            };
            // Four saved registers and two words for the stacked options.
            constexpr std::uint32_t frame_bytes = 6U * 4U;
            return call.setup_deferred_arm_frontend(
                code, std::as_bytes(std::span { targets }), frame_bytes);
        }

        bool setup_call_and_release(UserlandHleCall& call,
            std::string_view symbol) const
        {
            if (!call.memory().supports_native_anywhere_search())
                return false;
            const auto target = call.guest_function_pointer(symbol);
            const auto release = call.guest_function_pointer("_CFRelease");
            if (!target || !release)
                return false;
            const std::array arguments { *target, *release, root_event_ };
            static constexpr std::uint8_t code[] {
#include "hid_call_and_release.inc"
            };
            return call.setup_deferred_arm_frontend(
                code, std::as_bytes(std::span { arguments }), 16U);
        }

        bool setup_collection(UserlandHleCall& call) const
        {
            // Keep the guest stack bounded. Larger collections use the
            // original one-factory-at-a-time transaction.
            constexpr std::size_t max_contacts = 10;
            if (event_.contacts.empty() || event_.contacts.size() > max_contacts ||
                !call.memory().supports_native_anywhere_search())
                return false;

            const auto hand = call.guest_function_pointer(create_digitizer);
            const auto finger = call.guest_function_pointer(create_finger);
            const auto append = call.guest_function_pointer("_IOHIDEventAppendEvent");
            const auto release = call.guest_function_pointer("_CFRelease");
            if (!hand || !finger || !append || !release)
                return false;

            std::array<FactoryFrame, max_contacts + 4> frames;
            frames[0] = digitizer(nullptr);
            frames[0].target = *hand;
            std::size_t count = 1;
            for (const auto& contact : event_.contacts) {
                frames[count] = digitizer(&contact);
                frames[count++].target = *finger;
            }
            if (report_ == DigitizerReport::DisplayWithMotion) {
                for (std::size_t i = 0; i < axis_count(); ++i) {
                    const auto target = call.guest_function_pointer(
                        i == 0 ? create_translation : create_polar);
                    if (!target)
                        return false;
                    frames[count] = motion_axis(i);
                    frames[count++].target = *target;
                }
            }
            static constexpr std::uint8_t code[] {
#include "hid_digitizer.inc"
            };
            // The ARM frame saves eight registers and copies twelve stack words.
            constexpr std::uint32_t frame_bytes = (8U + 12U) * 4U;
            if (!call.setup_deferred_arm_frontend(code,
                    std::as_bytes(std::span { frames }.first(count)), frame_bytes))
                return false;
            auto& r = call.cpu().registers();
            r[0] = *append;
            r[1] = *release;
            r[2] = static_cast<std::uint32_t>(count - 1);
            return true;
        }
#endif

        void setup(UserlandHleCall& call)
        {
            auto& r = call.cpu().registers();
            switch (step_) {
            case Step::LegacyAmbientLight: {
                // The 1.x constructor emits event type 11 with integer
                // illuminance. Its ARM ABI packs time in r1/r2.
                const auto lux =
                    std::get<HidEventQueue::AmbientLight>(event_.input).lux;
                r[0] = 0U;
                r[1] = static_cast<std::uint32_t>(event_.timestamp);
                r[2] = static_cast<std::uint32_t>(event_.timestamp >> 32U);
                r[3] = std::bit_cast<std::uint32_t>(static_cast<float>(lux));
#ifdef __ANDROID__
                if (setup_sensor_report(call)) {
                    step_ = Step::ReportBytes;
                    report_batched_ = true;
                    break;
                }
#endif
                r[13] -= 16U;
                static_cast<void>(call.memory().write32(r[13], 0U));
                break;
            }
            case Step::LegacyAccelerometer: {
                // The 1.x constructor uses event type 12 and writes the three
                // axes as 16.16 values. Its ARM ABI packs time in r1/r2.
                const auto& acceleration =
                    std::get<HidEventQueue::Acceleration>(event_.input);
                r[0] = 0U;
                r[1] = static_cast<std::uint32_t>(event_.timestamp);
                r[2] = static_cast<std::uint32_t>(event_.timestamp >> 32U);
                r[3] = std::bit_cast<std::uint32_t>(acceleration.x);
#ifdef __ANDROID__
                if (setup_acceleration(call, acceleration)) {
                    acceleration_batched_ = true;
                    break;
                }
#endif
                r[13] -= 16U;
                const std::array arguments {
                    std::bit_cast<std::uint32_t>(acceleration.y),
                    std::bit_cast<std::uint32_t>(acceleration.z), 0U
                };
                static_cast<void>(call.memory().copy_in(
                    r[13], std::as_bytes(std::span { arguments })));
                break;
            }
            case Step::AmbientLight:
            case Step::Accelerometer:
                // Let the firmware select its complete event data size. The
                // specialized axis constructor may allocate an older payload
                // size than its own event validation/copy routines require.
                r[13] -= 16U;
                r[0] = 0U;
                r[1] = step_ == Step::AmbientLight
                           ? Arm32AmbientLightEventAbi::type
                           : Arm32AccelerationEventAbi::type;
                r[2] = static_cast<std::uint32_t>(event_.timestamp);
                r[3] = static_cast<std::uint32_t>(event_.timestamp >> 32U);
                static_cast<void>(call.memory().write32(r[13], 0U));
                break;
            case Step::SerializeReport:
                r[0] = 0U;
                r[1] = root_event_;
                r[2] = 0U;
                break;
            case Step::ReportLength:
            case Step::ReportBytes:
                r[0] = report_data_;
                break;
            case Step::ReleaseReport:
                r[0] = report_data_;
#ifdef __ANDROID__
                if (report_batched_ && setup_call_and_release(call, "_CFRelease"))
                    step_ = Step::ReleaseEvent;
#endif
                break;
            case Step::AccelerationAxis: {
                const auto* ambient =
                    std::get_if<HidEventQueue::AmbientLight>(&event_.input);
                float value;
                if (ambient) {
                    value = static_cast<float>(ambient->lux);
                } else {
                const auto& acceleration =
                    std::get<HidEventQueue::Acceleration>(event_.input);
                    const std::array axes { acceleration.x, acceleration.y,
                        acceleration.z };
                    value = axes[acceleration_axis_];
                }
                r[0] = root_event_;
                r[1] = ambient ? Arm32AmbientLightEventAbi::illuminance
                               : Arm32AccelerationEventAbi::first_axis +
                                     acceleration_axis_;
                r[2] = std::bit_cast<std::uint32_t>(value);
                break;
            }
            case Step::Keyboard: {
                const auto& key =
                    std::get<HidEventQueue::KeyboardInput>(event_.input);
                // Darwin ARM32 packs timestamp into r1/r2, with usage,
                // down and options as the three remaining stack arguments.
                r[13] -= 16U;
                r[0] = 0U;
                r[1] = static_cast<std::uint32_t>(event_.timestamp);
                r[2] = static_cast<std::uint32_t>(event_.timestamp >> 32U);
                r[3] = key.usage_page;
                const std::array<std::uint32_t, 3> arguments { key.usage,
                    key.down ? 1U : 0U, 0U };
                static_cast<void>(call.memory().copy_in(
                    r[13], std::as_bytes(std::span { arguments })));
                break;
            }
            case Step::Hand:
                if (!observer_ && !call.symbol_address(dispatch_event)) {
                    report_ = DigitizerReport::DisplayWithMotion;
                    if (motion_.polar && !call.symbol_address(create_polar))
                        motion_.polar.reset();
                }
#ifdef __ANDROID__
                if (setup_collection(call)) {
                    collection_batched_ = true;
                    break;
                }
#endif
                prepare_factory(call, digitizer(nullptr),
                    Arm32DigitizerEventProfile::stack_scratch_bytes, 12U);
                break;
            case Step::Finger:
                prepare_factory(call, digitizer(&event_.contacts[finger_index_]),
                    Arm32DigitizerEventProfile::stack_scratch_bytes, 10U);
                break;
            case Step::Motion:
                prepare_factory(call, motion_axis(axis_index_), 16U, 3U);
                break;
            case Step::Append:
            case Step::AppendMotion:
                r[0] = root_event_;
                r[1] = child_event_;
                r[2] = 0U;
                break;
            case Step::ReleaseFinger:
            case Step::ReleaseMotion:
            case Step::AbortChild:
                r[0] = child_event_;
                break;
            case Step::SetSender:
                // Darwin ARM32 packs the registry entry ID into r1/r2.
                r[0] = root_event_;
                r[1] = static_cast<std::uint32_t>(sender_id_);
                r[2] = static_cast<std::uint32_t>(sender_id_ >> 32U);
                break;
            case Step::CreateSenderNumber:
                r[13] -= 16U;
                r[0] = 0U;
                r[1] = 4U; // kCFNumberSInt64Type
                r[2] = r[13];
                static_cast<void>(call.memory().write32(r[13],
                    static_cast<std::uint32_t>(sender_id_)));
                static_cast<void>(call.memory().write32(r[13] + 4U,
                    static_cast<std::uint32_t>(sender_id_ >> 32U)));
                break;
            case Step::CopyService:
                r[0] = system_;
                r[1] = sender_number_;
                break;
            case Step::ReleaseSenderNumber:
                r[0] = sender_number_;
                break;
            case Step::CopyDispatchQueue:
                r[0] = service_;
                break;
            case Step::CreateDeliveryContext: {
                r[13] -= 16U;
                const std::array values { service_, root_event_ };
                static_cast<void>(call.memory().copy_in(
                    r[13], std::as_bytes(std::span { values })));
                r[0] = 0U;
                r[1] = r[13];
                r[2] = values.size();
                r[3] = *call.symbol_address("_kCFTypeArrayCallBacks");
                break;
            }
            case Step::EnqueueService:
                record_handoff(call);
                r[0] = dispatch_queue_;
                r[1] = delivery_context_;
                r[2] = delivery_callback_;
                break;
            case Step::ReleaseDispatchQueue:
                r[0] = dispatch_queue_;
                break;
            case Step::DispatchService:
                record_handoff(call);
                // Enter the firmware's hardware service callback. It owns
                // device metadata, service filters and session routing.
                HidServiceDelivery::prepare_legacy_callback(
                    call, service_, root_event_);
                break;
            case Step::ReleaseService:
                r[0] = service_;
                break;
            case Step::Dispatch:
            case Step::SessionCallback:
                r[0] = system_;
                if (step_ == Step::Dispatch) {
                    r[1] = root_event_;
                } else {
                    r[1] = 0U;
                    r[2] = 0U;
                    r[3] = root_event_;
                }
#ifdef __ANDROID__
                // A direct firmware callback takes at most four arguments
                // and returns no object. Queue delivery and service lookup
                // have separate ownership rules and keep their own steps.
                if (setup_call_and_release(call,
                        step_ == Step::Dispatch ? dispatch_event : session_callback)) {
                    handed_off_ = true;
                    step_ = Step::ReleaseEvent;
                }
#endif
                record_handoff(call);
                break;
            case Step::Callback:
                r[0] = observer_->target;
                r[1] = observer_->refcon;
                r[2] = observer_->client;
                r[3] = root_event_;
                break;
            case Step::ReleaseEvent:
                r[0] = root_event_;
                break;
            }
        }

        void complete(UserlandHleCall& call)
        {
            const char* symbol = nullptr;
            switch (step_) {
            case Step::LegacyAmbientLight:
            case Step::LegacyAccelerometer:
            case Step::AmbientLight:
            case Step::Accelerometer:
                if (acceleration_batched_) {
                    completion_(call.argument(0) != 0, event_);
                    return;
                }
                root_event_ = call.argument(0);
                if (!root_event_) {
                    completion_(handed_off_, event_);
                    return;
                }
                if (step_ == Step::LegacyAmbientLight) {
                    step_ = Step::SerializeReport;
                    symbol = "_IOHIDEventCreateData";
                } else if (step_ == Step::LegacyAccelerometer) {
                    step_ = Step::Dispatch;
                    symbol = dispatch_event;
                } else {
                    step_ = Step::AccelerationAxis;
                    symbol = set_float;
                }
                break;
            case Step::SerializeReport:
                report_data_ = call.argument(0);
                step_ = Step::ReportLength;
                symbol = "_CFDataGetLength";
                break;
            case Step::ReportLength:
                report_length_ = call.argument(0);
                step_ = Step::ReportBytes;
                symbol = "_CFDataGetBytePtr";
                break;
            case Step::ReportBytes: {
                if (report_batched_) {
                    root_event_ = call.argument(3);
                    if (!root_event_) {
                        completion_(handed_off_, event_);
                        return;
                    }
                    report_data_ = call.argument(2);
                    if (!report_data_) {
                        step_ = Step::ReleaseEvent;
                        symbol = "_CFRelease";
                        break;
                    }
                    report_length_ = call.argument(1);
                    if (!report_length_ || !call.argument(0) ||
                        !call.memory().accessible(call.argument(0),
                            report_length_, MemoryPermission::Read)) {
                        step_ = Step::ReleaseReport;
                        symbol = "_CFRelease";
                        break;
                    }
                }
                std::vector<std::byte> data(report_length_);
                const bool copied = call.memory().copy_out(call.argument(0), data);
                if (!report_batched_ || copied)
                    report_delivery_(call, data);
                step_ = Step::ReleaseReport;
                symbol = "_CFRelease";
                break;
            }
            case Step::ReleaseReport:
                step_ = Step::ReleaseEvent;
                symbol = "_CFRelease";
                break;
            case Step::AccelerationAxis:
                if (std::holds_alternative<HidEventQueue::AmbientLight>(
                        event_.input)) {
                    step_ = Step::ReleaseMotion;
                    complete(call);
                    return;
                }
                if (step_ == Step::AccelerationAxis &&
                    ++acceleration_axis_ <
                        Arm32AccelerationEventAbi::axis_count) {
                    symbol = set_float;
                    break;
                }
                step_ = Step::Dispatch;
                symbol = dispatch_event;
                break;
            case Step::Hand:
                root_event_ = call.argument(0);
                if (!root_event_) {
                    completion_(handed_off_, event_);
                    return;
                }
                if (collection_batched_) {
                    // All children are now owned by the hand. Rejoin the
                    // ordinary sender, callback and dispatch selection.
                    step_ = Step::ReleaseMotion;
                    complete(call);
                    return;
                }
                step_ = Step::Finger;
                symbol = create_finger;
                break;
            case Step::Finger:
                child_event_ = call.argument(0);
                step_ = child_event_ ? Step::Append : Step::ReleaseEvent;
                symbol = child_event_ ? "_IOHIDEventAppendEvent" : "_CFRelease";
                break;
            case Step::Append:
                step_ = Step::ReleaseFinger;
                symbol = "_CFRelease";
                break;
            case Step::Keyboard:
                root_event_ = call.argument(0);
                if (!root_event_) {
                    completion_(handed_off_, event_);
                    return;
                }
                // Hardware keys use the registered service's native filters.
                [[fallthrough]];
            case Step::ReleaseFinger:
                child_event_ = 0U;
                if (step_ == Step::ReleaseFinger &&
                    ++finger_index_ < event_.contacts.size()) {
                    step_ = Step::Finger;
                    symbol = create_finger;
                    break;
                }
                if (report_ == DigitizerReport::DisplayWithMotion) {
                    step_ = Step::Motion;
                    symbol = create_translation;
                    break;
                }
                [[fallthrough]];
            case Step::ReleaseMotion:
                child_event_ = 0U;
                if (step_ == Step::ReleaseMotion && !collection_batched_ &&
                    axis_index_ + 1U < axis_count()) {
                    ++axis_index_;
                    step_ = Step::Motion;
                    symbol = create_polar;
                    break;
                }
                if (sender_id_ && call.symbol_address("_IOHIDEventSetSenderID")) {
                    step_ = Step::SetSender;
                    symbol = "_IOHIDEventSetSenderID";
                    break;
                }
                [[fallthrough]];
            case Step::SetSender:
                if (observer_) {
                    step_ = Step::Callback;
                } else if (std::holds_alternative<HidEventQueue::AmbientLight>(
                               event_.input)) {
                    step_ = Step::SerializeReport;
                    symbol = "_IOHIDEventCreateData";
                } else if (sender_id_ &&
                           call.symbol_address(dispatch_service) &&
                    call.symbol_address(copy_service) &&
                    call.symbol_address(create_number)) {
                    step_ = Step::CreateSenderNumber;
                    symbol = create_number;
                } else {
                    step_ = Step::Dispatch;
                    symbol = dispatch_event;
                }
                break;
            case Step::Motion:
                child_event_ = call.argument(0);
                step_ = child_event_ ? Step::AppendMotion : Step::ReleaseEvent;
                symbol = child_event_ ? "_IOHIDEventAppendEvent" : "_CFRelease";
                break;
            case Step::AppendMotion:
                step_ = Step::ReleaseMotion;
                symbol = "_CFRelease";
                break;
            case Step::CreateSenderNumber:
                sender_number_ = call.argument(0);
                step_ = sender_number_ ? Step::CopyService : Step::Dispatch;
                symbol = sender_number_ ? copy_service
                                        : dispatch_event;
                break;
            case Step::CopyService:
                service_ = call.argument(0);
                step_ = Step::ReleaseSenderNumber;
                symbol = "_CFRelease";
                break;
            case Step::ReleaseSenderNumber:
                if (service_ && HidServiceDelivery::available(call)) {
                    step_ = Step::CopyDispatchQueue;
                    symbol = "__IOHIDServiceCopyDispatchQueue";
                } else {
                    step_ = service_ ? Step::DispatchService : Step::Dispatch;
                    symbol = service_ ? dispatch_service
                                      : dispatch_event;
                }
                break;
            case Step::CopyDispatchQueue:
                dispatch_queue_ = call.argument(0);
                // Run-loop-only services retain their synchronous callback.
                if (!dispatch_queue_) {
                    step_ = Step::DispatchService;
                    symbol = dispatch_service;
                    break;
                }
                delivery_callback_ =
                    HidServiceDelivery::callback(call).value_or(0U);
                step_ = delivery_callback_ ? Step::CreateDeliveryContext
                                           : Step::ReleaseDispatchQueue;
                symbol = delivery_callback_ ? "_CFArrayCreate"
                                            : "_dispatch_release";
                break;
            case Step::CreateDeliveryContext:
                delivery_context_ = call.argument(0);
                step_ = delivery_context_ ? Step::EnqueueService
                                          : Step::ReleaseDispatchQueue;
                symbol = delivery_context_ ? "_dispatch_async_f"
                                           : "_dispatch_release";
                break;
            case Step::EnqueueService:
                handed_off_ = true;
                step_ = Step::ReleaseDispatchQueue;
                symbol = "_dispatch_release";
                break;
            case Step::ReleaseDispatchQueue:
                if (!handed_off_) {
                    step_ = Step::DispatchService;
                    symbol = dispatch_service;
                    break;
                }
                [[fallthrough]];
            case Step::DispatchService:
                handed_off_ = true;
                step_ = Step::ReleaseService;
                symbol = "_CFRelease";
                break;
            case Step::Dispatch:
            case Step::SessionCallback:
            case Step::Callback:
                handed_off_ = true;
                [[fallthrough]];
            case Step::ReleaseService:
            case Step::AbortChild:
                step_ = Step::ReleaseEvent;
                symbol = "_CFRelease";
                break;
            case Step::ReleaseEvent:
                completion_(handed_off_, event_);
                return;
            }
            // All event kinds, including digitizers after service lookup,
            // share the session callback on firmware without native dispatch.
            if (step_ == Step::Dispatch && !call.symbol_address(symbol)) {
                step_ = Step::SessionCallback;
                symbol = session_callback;
            }
            const auto setup = [self = shared_from_this()](
                                   UserlandHleCall& next) {
                self->setup(next);
            };
            const auto completed = [self = shared_from_this()](
                                       UserlandHleCall& next) {
                self->complete(next);
            };
            const auto queued = step_ == Step::Callback
                                    ? call.continue_deferred_guest_callback(
                                          observer_->callback, setup, completed)
                                    : call.continue_deferred_guest_function(
                                          symbol, setup, completed);
            if (queued)
                return;
            // A child factory may be unavailable after the hand or previous
            // fingers have been allocated. Release the partial collection.
            if (std::holds_alternative<TouchInput>(event_.input) &&
                root_event_ && step_ != Step::ReleaseEvent) {
                step_ = child_event_ ? Step::AbortChild : Step::ReleaseEvent;
                if (call.continue_deferred_guest_function(
                        "_CFRelease", setup, completed))
                    return;
            }
            completion_(handed_off_, event_);
        }
        HidEventQueue::Event event_;
        std::uint32_t system_ { };
        std::optional<HidEventQueue::Observer> observer_;
        DisplayGeometry geometry_;
        DarwinVersion digitizer_abi_;
        std::uint64_t sender_id_ { };
        HidEventTransaction::HandMotion motion_ { };
        std::size_t axis_index_ { };
        DigitizerReport report_ { DigitizerReport::Normalized };
        Completion completion_;
        HidEventTransaction::ReportDelivery report_delivery_;
        std::uint32_t report_data_ { }, report_length_ { };
        Step step_;
        bool handed_off_ { };
        bool collection_batched_ { };
        bool report_batched_ { };
        bool acceleration_batched_ { };
        std::uint32_t acceleration_axis_ { };
        std::uint32_t root_event_ { };
        std::uint32_t child_event_ { };
        std::size_t finger_index_ { };
        std::uint32_t sender_number_ { };
        std::uint32_t service_ { };
        std::uint32_t dispatch_queue_ { };
        std::uint32_t delivery_callback_ { };
        std::uint32_t delivery_context_ { };
    };

} // namespace

bool HidEventTransaction::enqueue(UserlandHleRegistry& registry,
    const HidEventQueue::Consumer& consumer, HidEventQueue::Event& event,
    DisplayGeometry geometry, DarwinVersion digitizer_abi,
    std::uint64_t sender_id, HandMotion motion,
    Completion completion, ReportDelivery report_delivery)
{
    return std::make_shared<NativeEventTransaction>(std::move(event),
        consumer.system, geometry, digitizer_abi, sender_id, motion,
        std::move(completion), std::move(report_delivery))
        ->start(registry, consumer.processor, &event);
}

bool HidEventTransaction::enqueue(UserlandHleRegistry& registry,
    const HidEventQueue::Observer& observer, HidEventQueue::Event event,
    DisplayGeometry geometry, DarwinVersion digitizer_abi,
    std::uint64_t sender_id, Completion completion)
{
    return std::make_shared<NativeEventTransaction>(std::move(event), observer,
        geometry, digitizer_abi, sender_id, std::move(completion))
        ->start(registry, observer.processor);
}

} // namespace ilemu
