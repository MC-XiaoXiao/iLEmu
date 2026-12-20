// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Adapt guest CoreAudio device properties and callbacks to the
// emulated audio hardware.

#include "media/core_audio_hle.hpp"
#include "media/openal_stream_compatibility.hpp"
#include "native_io_trace.hpp"
#include "media/audio_output_gain.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <limits>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "foundation/address_space.hpp"
#include "media/audio.hpp"
#include "media/audio_input.hpp"
#include "foundation/cpu.hpp"
#include "foundation/output.hpp"
#include "foundation/userland_hle.hpp"

namespace ilemu {
namespace {

    constexpr std::string_view core_audio_image {
        "/CoreAudio.framework/CoreAudio"
    };
    constexpr std::uint32_t wolfson_device = 2;
    constexpr std::uint32_t wolfson_stream = 3;
    constexpr std::uint32_t baseband_output_device = 4;
    constexpr std::uint32_t baseband_output_stream = 5;
    constexpr std::uint32_t baseband_input_device = 6;
    constexpr std::uint32_t baseband_input_stream = 7;
    constexpr std::uint32_t system_object = 1;
    constexpr std::uint32_t device_uid_property = 0x75696420; // 'uid '
    constexpr std::uint32_t device_for_uid_property = 0x64756964; // 'duid'
    constexpr std::uint32_t default_output_property = 0x644f7574; // 'dOut'
    constexpr std::uint32_t device_name_property = 0x6e616d65; // 'name'
    constexpr std::uint32_t device_streams_property = 0x73746d23; // 'stm#'
    constexpr std::uint32_t nominal_sample_rate_property = 0x6e737274; // 'nsrt'
    constexpr std::uint32_t available_sample_rates_property =
        0x6e737223; // 'nsr#'
    constexpr std::uint32_t buffer_frame_size_property = 0x6673697a; // 'fsiz'
    constexpr std::uint32_t volume_scalar_property = 0x766f6c6d; // 'volm'
    constexpr std::uint32_t device_is_running_property = 0x676f696e; // 'goin'
    constexpr std::uint32_t physical_format_property = 0x70667420; // 'pft '
    constexpr std::uint32_t available_physical_formats_property =
        0x70667461; // 'pfta'
    constexpr std::uint32_t jack_connected_property = 0x6a61636b; // 'jack'
    constexpr std::uint32_t device_mute_property = 0x646d7574; // 'dmut'
    constexpr std::uint32_t mute_property = 0x6d757465; // 'mute'
    constexpr std::uint32_t solo_property = 0x736f6c6f; // 'solo'
    constexpr std::uint32_t unsupported_property = 0x77686f3f; // 'who?'
    constexpr std::uint32_t parameter_error = 0xffffffce; // -50
    constexpr std::string_view virtual_device_name {
        "WM8758 Output Device audio0"
    };
    constexpr std::string_view baseband_output_name { "Baseband Output" };
    constexpr std::string_view baseband_input_name { "Baseband Input" };
    constexpr double media_sample_rate = 44100.0;
    constexpr double telephony_sample_rate = 8000.0;
    constexpr std::uint32_t linear_pcm_format = 0x6c70636d; // 'lpcm'
    constexpr std::uint32_t linear_pcm_flags = 0xc; // signed integer, packed
    constexpr std::uint32_t stream_format_size = 40;
    constexpr std::uint32_t ranged_stream_format_size = 56;
    constexpr std::uint32_t audio_timestamp_size = 64;
    constexpr std::uint32_t audio_timestamp_flags_offset = 56;
    constexpr std::uint32_t audio_timestamp_sample_time_valid = 1U << 0U;
    constexpr std::uint32_t audio_timestamp_host_time_valid = 1U << 1U;
    constexpr std::uint32_t audio_timestamp_rate_scalar_valid = 1U << 2U;
    constexpr std::uint32_t audio_buffer_list_size = 16;
    // The firmware mixer calls into libSystem and can use over 5 KiB just
    // playing an alert. A one-page stack overwrites the adjacent PCM buffer.
    constexpr std::uint32_t callback_stack_size = 64U * 1024U;
    constexpr std::uint32_t callback_stack_argument_space = 16;
    constexpr std::uint32_t maximum_buffer_frame_size = 16384;
    constexpr std::uint64_t virtual_time_units_per_second = 1'000'000'000ULL;
    constexpr std::uint32_t arm_user_mode = 0x10U;
    constexpr std::uint32_t arm_thumb_state_bit = 1U << 5U;

    struct DeviceDescription {
        std::uint32_t identifier;
        std::uint32_t stream;
        std::string_view name;
        bool input;
        double default_sample_rate;
        std::uint32_t default_channel_count;
        AudioStopMode stop_mode;
    };

    constexpr std::array devices {
        DeviceDescription { wolfson_device, wolfson_stream, virtual_device_name,
            false, media_sample_rate, 2U, AudioStopMode::Immediate },
        DeviceDescription { baseband_output_device, baseband_output_stream,
            baseband_output_name, false, media_sample_rate, 2U,
            AudioStopMode::FadeOut },
        DeviceDescription { baseband_input_device, baseband_input_stream,
            baseband_input_name, true, telephony_sample_rate, 1U,
            AudioStopMode::Immediate },
    };

    // The 32-bit HAL uses constant CFStrings for lookup keys and inline
    // single-byte strings for the UIDs returned by IOAudio2 devices.
    bool matches_uid(const AddressSpace& memory, std::uint32_t string,
        std::string_view expected)
    {
        if (!string || string > UINT32_MAX - 16U)
            return false;
        const auto flags = memory.read32(string + 4U).value_or(0);
        const auto data = string + 8U;
        const bool inline_string = (flags & 0x60U) == 0;
        const bool length_byte = (flags & 0x04U) != 0;
        if ((flags & 0x10U) || inline_string != length_byte)
            return false;
        if (inline_string ? memory.read8(data) != expected.size()
                          : memory.read32(data + 4U) != expected.size())
            return false;
        const auto bytes =
            inline_string ? data + 1U : memory.read32(data).value_or(0);
        if (!bytes)
            return false;
        const auto value = memory.read_bytes(bytes, expected.size());
        return value && std::memcmp(value->data(), expected.data(),
                            expected.size()) == 0;
    }

    // AudioValueTranslation contains two pointer/size pairs. The translated
    // AudioDeviceID belongs in the output cell, not in the structure itself.
    std::uint32_t virtual_device_output(
        const AddressSpace& memory, std::uint32_t translation)
    {
        if (translation > UINT32_MAX - 16U ||
            memory.read32(translation + 4U) != 4U ||
            memory.read32(translation + 12U) != 4U)
            return 0;
        const auto input = memory.read32(translation).value_or(0);
        if (!input || !matches_uid(memory, memory.read32(input).value_or(0),
                          "Virtual Audio Device"))
            return 0;
        return memory.read32(translation + 8U).value_or(0);
    }

    const DeviceDescription* find_device(std::uint32_t identifier)
    {
        const auto result = std::ranges::find(
            devices, identifier, &DeviceDescription::identifier);
        return result == devices.end() ? nullptr : &*result;
    }

    bool host_owns_io_proc(std::uint32_t device, std::uint32_t fallback_output)
    {
        return find_device(device) || (device && device == fallback_output);
    }

    const DeviceDescription* find_stream(std::uint32_t identifier)
    {
        const auto result =
            std::ranges::find(devices, identifier, &DeviceDescription::stream);
        return result == devices.end() ? nullptr : &*result;
    }

    double default_device_sample_rate(const DeviceDescription& device)
    {
        return device.default_sample_rate;
    }

    std::uint32_t default_device_channel_count(const DeviceDescription& device)
    {
        return device.default_channel_count;
    }

    bool is_route_property(std::uint32_t property)
    {
        // The first-generation CoreAudio driver represents hardware crosspoints
        // as printable four-character source-to-destination selectors (for
        // example, "bb2w"). Treat the family as virtual routing state,
        // independent of any particular source or codec name.
        const std::array characters {
            static_cast<unsigned char>(property >> 24U),
            static_cast<unsigned char>(property >> 16U),
            static_cast<unsigned char>(property >> 8U),
            static_cast<unsigned char>(property),
        };
        const auto printable = std::ranges::all_of(characters,
            [](const auto value) { return value >= 0x20U && value <= 0x7eU; });
        const auto separator = static_cast<unsigned char>('2');
        return printable && characters.front() != separator &&
               characters.back() != separator &&
               std::ranges::count(characters, separator) == 1;
    }

    bool is_boolean_hardware_control(std::uint32_t property)
    {
        return is_route_property(property) ||
               property == device_mute_property || property == mute_property ||
               property == solo_property;
    }

    std::string property_name(std::uint32_t property)
    {
        std::array<char, 5> text { };
        text[0] = static_cast<char>((property >> 24U) & 0xffU);
        text[1] = static_cast<char>((property >> 16U) & 0xffU);
        text[2] = static_cast<char>((property >> 8U) & 0xffU);
        text[3] = static_cast<char>(property & 0xffU);
        return text.data();
    }

    void log_property(UserlandHleCall& call, std::string_view operation,
        std::uint32_t property, std::uint32_t status)
    {
        std::ostringstream message;
        message << "[coreaudio-device] " << operation
                << " pid=" << call.process_id()
                << " property=" << std::quoted(property_name(property))
                << " id=0x" << std::hex << property << " status=0x" << status;
        call.output().line(message.str());
    }

    bool write_sized_data(UserlandHleCall& call, std::uint32_t size_address,
        std::uint32_t data_address, std::span<const std::byte> data)
    {
        const auto capacity = call.memory().read32(size_address).value_or(0);
        return capacity >= data.size() &&
               (data.empty() || call.memory().copy_in(data_address, data)) &&
               call.write32(
                   size_address, static_cast<std::uint32_t>(data.size()));
    }

    void store32(
        std::span<std::byte> data, std::size_t offset, std::uint32_t value)
    {
        std::memcpy(data.data() + offset, &value, sizeof(value));
    }

    void store64(
        std::span<std::byte> data, std::size_t offset, std::uint64_t value)
    {
        std::memcpy(data.data() + offset, &value, sizeof(value));
    }

    std::optional<double> read_double(
        AddressSpace& memory, std::uint32_t address)
    {
        const auto low = memory.read32(address);
        const auto high = memory.read32(address + sizeof(std::uint32_t));
        if (!low || !high)
            return std::nullopt;
        const auto encoded = static_cast<std::uint64_t>(*low) |
                             (static_cast<std::uint64_t>(*high) << 32U);
        return std::bit_cast<double>(encoded);
    }

    std::array<std::byte, stream_format_size> stream_format(
        double sample_rate, std::uint32_t channels)
    {
        std::array<std::byte, stream_format_size> result { };
        const auto bytes_per_frame =
            channels * static_cast<std::uint32_t>(sizeof(std::int16_t));
        store64(result, 0, std::bit_cast<std::uint64_t>(sample_rate));
        store32(result, 8, linear_pcm_format);
        store32(result, 12, linear_pcm_flags);
        store32(result, 16, bytes_per_frame); // bytes per packet
        store32(result, 20, 1); // frames per packet
        store32(result, 24, bytes_per_frame);
        store32(result, 28, channels);
        store32(result, 32, 16); // bits per channel
        return result;
    }

    std::array<std::byte, sizeof(double) * 2> sample_rate_range(
        double sample_rate)
    {
        std::array<std::byte, sizeof(double) * 2> result { };
        const auto encoded = std::bit_cast<std::uint64_t>(sample_rate);
        store64(result, 0, encoded);
        store64(result, sizeof(double), encoded);
        return result;
    }

    std::array<std::byte, ranged_stream_format_size> ranged_stream_format(
        double sample_rate, std::uint32_t channels)
    {
        std::array<std::byte, ranged_stream_format_size> result { };
        const auto format = stream_format(sample_rate, channels);
        const auto range = sample_rate_range(sample_rate);
        std::ranges::copy(format, result.begin());
        std::ranges::copy(range, result.begin() + stream_format_size);
        return result;
    }

    bool write_timestamp(AddressSpace& memory, std::uint32_t address,
        std::uint64_t sample_time, std::uint64_t host_time)
    {
        std::array<std::byte, audio_timestamp_size> timestamp { };
        store64(timestamp, 0,
            std::bit_cast<std::uint64_t>(static_cast<double>(sample_time)));
        store64(timestamp, 8, host_time);
        store64(timestamp, 16, std::bit_cast<std::uint64_t>(1.0));
        store32(timestamp, audio_timestamp_flags_offset,
            audio_timestamp_sample_time_valid |
                audio_timestamp_host_time_valid |
                audio_timestamp_rate_scalar_valid);
        return memory.copy_in(address, timestamp);
    }

} // namespace

CoreAudioHle::CoreAudioHle(UserlandHleRegistry& registry,
    std::shared_ptr<AudioService> service, CallbackThreadLayoutQuery query,
    InputQuery input)
    : registry_ { registry }
    , service_ { std::move(service) }
    , callback_thread_layout_ { std::move(query) }
    , input_route_ { std::move(input) }
{
    register_openal_stream_compatibility(registry);
    // The original duplex HAL has no input switch or source selection.
    // Its AudioQueue consumer runs synchronously inside the IOProc. Observe
    // demand for one period at a time and leave queue processing to firmware.
    registry.register_function("/AudioToolbox.framework/AudioToolbox",
        "__ZN16AudioQueueObject15EnqueuePCMInputERK14AudioTimeStampiRK15AudioBufferList",
        [this](UserlandHleCall& call) {
            for (auto& [id, io] : native_io_procs_) {
                if (io.in_flight && io.processor == call.cpu().processor_id())
                    io.input_queued = true;
            }
            call.resume_original_persistently();
        });
    const auto register_function = [&](std::string symbol, auto handler) {
        registry.register_function(std::string { core_audio_image },
            std::move(symbol),
            [this, handler](UserlandHleCall& call) { (this->*handler)(call); });
    };
    register_function(
        "_AudioDeviceGetPropertyInfo", &CoreAudioHle::device_property_info);
    register_function(
        "_AudioDeviceGetProperty", &CoreAudioHle::device_property);
    register_function(
        "_AudioDeviceSetProperty", &CoreAudioHle::device_set_property);
    register_function(
        "_AudioStreamGetPropertyInfo", &CoreAudioHle::stream_property_info);
    register_function(
        "_AudioStreamGetProperty", &CoreAudioHle::stream_property);
    register_function(
        "_AudioStreamSetProperty", &CoreAudioHle::stream_set_property);
    register_function(
        "_AudioObjectGetPropertyData", &CoreAudioHle::object_property);
    register_function(
        "_AudioObjectSetPropertyData", &CoreAudioHle::object_set_property);
    register_function(
        "_AudioDeviceCreateIOProcID", &CoreAudioHle::create_native_io_proc);
    register_function(
        "_AudioDeviceDestroyIOProcID", &CoreAudioHle::destroy_native_io_proc);
    register_function("_AudioDeviceAddIOProc", &CoreAudioHle::add_io_proc);
    register_function(
        "_AudioDeviceRemoveIOProc", &CoreAudioHle::remove_io_proc);
    register_function("_AudioDeviceStart", &CoreAudioHle::start_io);
    register_function("_AudioDeviceStop", &CoreAudioHle::stop_io);
    register_function(
        "_AudioDeviceStartAtTime", &CoreAudioHle::start_native_io_at_time);

    for (const auto* symbol : { "_AudioDeviceAddPropertyListener",
             "_AudioDeviceRemovePropertyListener",
             "_AudioObjectAddPropertyListener",
             "_AudioObjectRemovePropertyListener" }) {
        register_function(symbol, &CoreAudioHle::property_listener);
    }
    for (const auto* symbol : { "_AudioHardwareAddPropertyListener",
             "_AudioHardwareRemovePropertyListener" }) {
        registry.register_function(std::string { core_audio_image }, symbol,
            [](UserlandHleCall& call) { call.set_return(0); });
    }
}

void CoreAudioHle::set_service(std::shared_ptr<AudioService> service)
{
    service_ = std::move(service);
}

void CoreAudioHle::set_output_gain(
    std::shared_ptr<AudioOutputGain> output_gain)
{
    output_gain_ = std::move(output_gain);
}

void CoreAudioHle::set_schedule_change_handler(ScheduleChangeHandler handler)
{
    schedule_change_handler_ = std::move(handler);
}

void CoreAudioHle::note_schedule_change() const
{
    if (schedule_change_handler_)
        schedule_change_handler_();
}

void CoreAudioHle::reset()
{
    const bool had_procs = !io_procs_.empty() || !native_io_procs_.empty();
    codec_device_ = 0;
    fallback_output_device_ = 0;
    io_procs_.clear();
    native_io_procs_.clear();
    next_native_io_proc_id_ = 0x70000000U;
    retired_io_proc_threads_.clear();
    stream_formats_.clear();
    if (had_procs)
        note_schedule_change();
}

float CoreAudioHle::device_output_gain(std::uint32_t device) const
{
    const auto volume = device_volumes_.find(device);
    const auto gain = volume == device_volumes_.end() ? 1.0F : volume->second;
    for (const auto property : { device_mute_property, mute_property }) {
        const auto key = (static_cast<std::uint64_t>(device) << 32U) | property;
        const auto control = hardware_control_states_.find(key);
        if (control != hardware_control_states_.end() && control->second != 0)
            return 0.0F;
    }
    return gain;
}

double CoreAudioHle::device_sample_rate(std::uint32_t device) const
{
    if (const auto configured = stream_formats_.find(device);
        configured != stream_formats_.end()) {
        return configured->second.sample_rate;
    }
    const auto* description = find_device(device);
    return description == nullptr ? 0.0
                                  : default_device_sample_rate(*description);
}

std::uint32_t CoreAudioHle::device_channel_count(std::uint32_t device) const
{
    if (const auto configured = stream_formats_.find(device);
        configured != stream_formats_.end()) {
        return configured->second.channel_count;
    }
    const auto* description = find_device(device);
    return description == nullptr ? 0U
                                  : default_device_channel_count(*description);
}

std::optional<std::uint64_t> CoreAudioHle::next_io_proc_deadline() const
{
    std::optional<std::uint64_t> deadline;
    for (const auto& [process_id, registration] : io_procs_) {
        static_cast<void>(process_id);
        if (!registration.running || registration.in_flight)
            continue;
        if (!deadline || registration.next_deadline < *deadline)
            deadline = registration.next_deadline;
    }
    for (const auto& [io_proc_id, registration] : native_io_procs_) {
        static_cast<void>(io_proc_id);
        if (!registration.running || registration.in_flight ||
            registration.starting)
            continue;
        if (!deadline || registration.next_deadline < *deadline)
            deadline = registration.next_deadline;
    }
    return deadline;
}

std::optional<CoreAudioHle::ScheduledIoProc> CoreAudioHle::take_due_io_proc(
    std::uint64_t now)
{
    const auto selected = std::find_if(
        io_procs_.begin(), io_procs_.end(), [now](const auto& entry) {
            const auto& registration = entry.second;
            return registration.running && !registration.in_flight &&
                   registration.next_deadline <= now;
        });
    const auto selected_native = std::find_if(native_io_procs_.begin(),
        native_io_procs_.end(), [now](const auto& entry) {
            const auto& registration = entry.second;
            return registration.running && !registration.in_flight &&
                   !registration.starting && registration.next_deadline <= now;
        });
    const bool use_native = selected == io_procs_.end() ||
                            (selected_native != native_io_procs_.end() &&
                                selected_native->second.next_deadline <
                                    selected->second.next_deadline);
    if (use_native && selected_native == native_io_procs_.end())
        return std::nullopt;
    if (!use_native && selected == io_procs_.end())
        return std::nullopt;

    auto& registration =
        use_native ? selected_native->second : selected->second;
    if (registration.pending_layout)
        apply_native_io_layout(registration);
    const auto& layout = registration.layout;
    const auto* device =
        registration.native ? nullptr : find_device(registration.device);
    const bool has_output = layout.output_sample_bytes != 0;
    const bool has_input = layout.input.channels != 0;
    if ((!registration.native && device == nullptr) ||
        registration.memory == nullptr || registration.callback_return == 0 ||
        (has_output &&
            (!registration.output_buffers || !layout.output_samples)) ||
        (has_input && !layout.input.address) || (!has_output && !has_input) ||
        registration.stack == 0) {
        registration.running = false;
        note_schedule_change();
        return std::nullopt;
    }

    const auto frames =
        registration.native ? layout.buffer_frame_size : buffer_frame_size_;
    const auto sample_rate = static_cast<std::uint64_t>(std::llround(
        registration.native ? layout.sample_rate
                            : device_sample_rate(device->identifier)));
    const auto period = std::max<std::uint64_t>(1U,
        static_cast<std::uint64_t>(frames) * virtual_time_units_per_second /
            sample_rate);

    if (registration.next_deadline == 0)
        registration.next_deadline = now;
    // The device clock advances even when the guest misses a buffer. Keep the
    // original clock phase and advance sample time alongside host time before
    // asking the guest to render the current period.
    const auto lateness = now - registration.next_deadline;
    const auto missed = lateness / period;
    registration.next_deadline += missed * period;
    registration.sample_time += missed * frames;
    registration.missed_periods += missed;
    registration.max_lateness_since_report =
        std::max(registration.max_lateness_since_report, lateness);

    const auto stack_pointer = registration.stack + callback_stack_size -
                               callback_stack_argument_space;
    bool output_ready = true;
    if (has_output) {
        const auto planes = layout.output_planes;
        const auto channels = registration.native
                                  ? layout.channel_count
                                  : device_channel_count(device->identifier);
        const auto plane_bytes = layout.output_sample_bytes / planes;
        output_ready =
            registration.memory->copy_in(
                layout.output_samples, registration.zero_output_samples) &&
            registration.memory->write32(registration.output_buffers, planes);
        for (std::uint32_t i = 0; output_ready && i < planes; ++i) {
            const auto entry = registration.output_buffers + 4U + 12U * i;
            output_ready =
                registration.memory->write32(entry, channels / planes) &&
                registration.memory->write32(entry + 4U, plane_bytes) &&
                registration.memory->write32(
                    entry + 8U, layout.output_samples + i * plane_bytes);
        }
    }
    bool input_ready = true;
    if (has_input) {
        const auto& input = layout.input;
        const auto route = input_route_(
            input.channels, std::exchange(registration.input_queued, false));
        if (!route.active && !has_output) {
            // VirtualAudio can remove a record-only route before stopping
            // its IOProc. The old input list is no longer valid in the HAL.
            registration.running = false;
            retire_io_proc_thread(registration);
            note_schedule_change();
            return std::nullopt;
        }
        const auto count = route.source ? route.source->read(layout.sample_rate,
                                              registration.input_mono)
                                        : 0U;
        auto mono = std::span { registration.input_mono };
        std::ranges::fill(mono.subspan(std::min(mono.size(), count)), 0);
        const auto pcm_size = mono.size() * input.frame_bytes * input.planes;
        input.format.encode_mono(mono,
            std::span { registration.input_buffers }.last(pcm_size),
            input.channels, input.planes > 1);
        input_ready = registration.memory->copy_in(
            input.address, registration.input_buffers);
    }
    const auto memory_ready =
        output_ready && input_ready &&
        write_timestamp(*registration.memory, registration.timestamp,
            registration.sample_time, registration.next_deadline) &&
        registration.memory->write32(
            stack_pointer, has_output ? registration.output_buffers : 0U) &&
        registration.memory->write32(
            stack_pointer + 4U, has_output ? registration.timestamp : 0U) &&
        registration.memory->write32(
            stack_pointer + 8U, registration.client_data);
    if (!memory_ready) {
        registration.running = false;
        note_schedule_change();
        return std::nullopt;
    }

    ScheduledIoProc callback;
    callback.process_id = registration.process_id;
    callback.native = registration.native;
    callback.io_proc_id = use_native ? selected_native->first : 0U;
    callback.processor = registration.processor;
    callback.registers[0] = registration.device;
    callback.registers[1] = registration.timestamp;
    callback.registers[2] = has_input ? layout.input.address : 0U;
    callback.registers[3] = has_input ? registration.timestamp : 0U;
    callback.registers[9] = registration.thread_r9;
    callback.cthread_self = registration.cthread_self;
    callback.registers[13] = stack_pointer;
    callback.registers[14] = registration.callback_return;
    callback.registers[15] = registration.callback & ~1U;
    callback.cpsr =
        arm_user_mode |
        ((registration.callback & 1U) != 0 ? arm_thumb_state_bit : 0U);
    callback.completion = [this, process_id = registration.process_id,
                              native = registration.native,
                              io_proc_id = callback.io_proc_id](
                              UserlandHleCall& call) {
        complete_io_proc(call, process_id, native, io_proc_id);
    };

    callback.period_nanoseconds = period;
    registration.next_deadline += period;
    registration.in_flight = true;
    note_schedule_change();
    if (registration.output != nullptr && registration.callback_count < 2U) {
        registration.output->line(
            "[coreaudio-device] io-proc schedule pid=" +
            std::to_string(registration.process_id) +
            " sequence=" + std::to_string(registration.callback_count + 1U) +
            " now=" + std::to_string(now) +
            " next=" + std::to_string(registration.next_deadline));
    }
    return callback;
}

void CoreAudioHle::io_proc_schedule_failed(
    std::uint32_t process_id, bool native, std::uint32_t io_proc_id)
{
    if (native) {
        if (const auto registration = native_io_procs_.find(io_proc_id);
            registration != native_io_procs_.end() &&
            registration->second.process_id == process_id) {
            registration->second.in_flight = false;
            registration->second.processor.reset();
            note_schedule_change();
        }
        return;
    }
    if (const auto registration = io_procs_.find(process_id);
        registration != io_procs_.end()) {
        registration->second.in_flight = false;
        registration->second.processor.reset();
        note_schedule_change();
    }
}

void CoreAudioHle::io_proc_thread_scheduled(std::uint32_t process_id,
    bool native, std::uint32_t io_proc_id, std::size_t processor)
{
    if (native) {
        if (const auto registration = native_io_procs_.find(io_proc_id);
            registration != native_io_procs_.end() &&
            registration->second.process_id == process_id) {
            registration->second.processor = processor;
        }
        return;
    }
    if (const auto registration = io_procs_.find(process_id);
        registration != io_procs_.end()) {
        registration->second.processor = processor;
    }
}

std::vector<std::size_t> CoreAudioHle::take_retired_io_proc_threads()
{
    auto result = std::move(retired_io_proc_threads_);
    retired_io_proc_threads_.clear();
    return result;
}

void CoreAudioHle::complete_io_proc(UserlandHleCall& call,
    std::uint32_t process_id, bool native, std::uint32_t io_proc_id)
{
    auto* registration = find_io_proc(process_id, native, io_proc_id);
    if (registration == nullptr)
        return;
    registration->in_flight = false;
    note_schedule_change();
    if (!registration->running) {
        retire_io_proc_thread(*registration);
        return;
    }
    const auto* device = native ? nullptr : find_device(registration->device);
    if (!native && device == nullptr)
        return;

    const auto& layout = registration->layout;
    const auto planes = layout.output_planes;
    const auto plane_bytes = layout.output_sample_bytes / planes;
    auto produced = plane_bytes;
    for (std::uint32_t i = 0; produced && i < planes; ++i) {
        produced = std::min(
            produced, call.memory()
                          .read32(registration->output_buffers + 8U + 12U * i)
                          .value_or(0));
    }
    const auto sample_bytes = layout.sample_format.bytes_per_sample();
    produced -= produced % sample_bytes;
    const auto byte_count = produced * planes;
    AudioPlayResult result;
    std::uint32_t peak = 0;
    const auto applied_gain = native
                                  ? (output_gain_ ? output_gain_->gain() : 1.0F)
                                  : device_output_gain(registration->device);
    if (byte_count != 0) {
        auto bytes = std::span { registration->captured_output_samples }.first(
            byte_count);
        // Native IOProcs may return a separate PCM buffer for each channel.
        // The host sink consumes interleaved samples, including short writes.
        auto source =
            planes == 1
                ? bytes
                : std::span { registration->captured_output_samples }.last(
                      layout.output_sample_bytes);
        if (call.memory().copy_out(layout.output_samples, source)) {
            if (planes > 1) {
                for (std::uint32_t i = 0; i < planes; ++i) {
                    for (std::uint32_t j = 0; j < produced; j += sample_bytes)
                        std::memcpy(
                            bytes.data() + j * planes + i * sample_bytes,
                            source.data() + i * plane_bytes + j, sample_bytes);
                }
            }
            const auto audible = std::any_of(bytes.begin(), bytes.end(),
                [](std::byte value) { return value != std::byte { }; });
            const auto service_source_active =
                service_ && service_->service_source_playing();
            if (!audible) {
                result.status = AudioPlayStatus::Queued;
            } else {
                AudioBuffer buffer;
                buffer.sample_rate =
                    native ? layout.sample_rate
                           : static_cast<std::uint32_t>(std::llround(
                                 device_sample_rate(device->identifier)));
                buffer.channel_count =
                    native ? static_cast<std::uint16_t>(layout.channel_count)
                           : static_cast<std::uint16_t>(
                                 device_channel_count(device->identifier));
                buffer.streaming = true;
                buffer.samples = layout.sample_format.decode(bytes, peak);
                if (service_source_active || !service_) {
                    result.status = AudioPlayStatus::Queued;
                } else {
                    result =
                        service_->queue_pcm(std::move(buffer), applied_gain);
                }
            }
        }
    }
    ++registration->callback_count;
    registration->peak_since_report =
        std::max(registration->peak_since_report, peak);
    registration->sample_time +=
        native ? layout.buffer_frame_size : buffer_frame_size_;
    if (registration->callback_count == 1U ||
        registration->callback_count % 32U == 0U ||
        result.status == AudioPlayStatus::SinkError) {
        call.output().line(
            "[coreaudio-device] io-proc pid=" + std::to_string(process_id) +
            " callbacks=" + std::to_string(registration->callback_count) +
            " bytes=" + std::to_string(byte_count) +
            " peak=" + std::to_string(registration->peak_since_report) +
            " missed-periods=" + std::to_string(registration->missed_periods) +
            " max-lateness-ns=" +
                std::to_string(registration->max_lateness_since_report) +
            " gain=" + std::to_string(applied_gain) +
            " status=" + std::to_string(static_cast<unsigned>(result.status)) +
            (result.detail.empty() ? std::string { }
                                   : " detail=" + result.detail));
        registration->peak_since_report = 0;
        registration->max_lateness_since_report = 0;
    }
}

CoreAudioHle::IoProcRegistration* CoreAudioHle::find_io_proc(
    std::uint32_t process_id, bool native, std::uint32_t io_proc_id)
{
    if (native) {
        const auto found = native_io_procs_.find(io_proc_id);
        return found != native_io_procs_.end() &&
                       found->second.process_id == process_id
                   ? &found->second
                   : nullptr;
    }
    const auto found = io_procs_.find(process_id);
    return found != io_procs_.end() ? &found->second : nullptr;
}

void CoreAudioHle::retire_io_proc_thread(IoProcRegistration& registration)
{
    if (!registration.in_flight && registration.processor) {
        retired_io_proc_threads_.push_back(*registration.processor);
        registration.processor.reset();
    }
}

void CoreAudioHle::stop_io_proc(UserlandHleCall& call,
    IoProcRegistration& registration, IoProcContinuation completion)
{
    if (registration.running) {
        registration.running = false;
        note_schedule_change();
    }
    retire_io_proc_thread(registration);
    if (!registration.in_flight ||
        registration.processor == call.cpu().processor_id()) {
        completion(call);
        return;
    }

    // The guest IOProc may hold render-graph locks or reader counts. Let its
    // return trampoline retire the worker once the guest has unwound them.
    call.suspend_until(
        [this, process_id = registration.process_id, device = registration.device,
            native = registration.native, io_proc_id = registration.io_proc_id] {
            const auto record = find_native_io_proc(
                native_io_procs_, process_id, device, io_proc_id);
            const auto* state = !native ? find_io_proc(process_id, false, 0)
                                : record == native_io_procs_.end() ? nullptr
                                                                   : &record->second;
            return state == nullptr || !state->in_flight || state->running;
        },
        std::move(completion));
}

void CoreAudioHle::device_property_info(UserlandHleCall& call)
{
    const auto* device = find_device(call.argument(0));
    if (device == nullptr) {
        call.resume_original_persistently();
        return;
    }
    const auto property = call.argument(3);
    std::uint32_t size = 0;
    bool writable = false;
    switch (property) {
    case device_name_property:
        size = static_cast<std::uint32_t>(device->name.size() + 1U);
        break;
    case device_streams_property:
        size = sizeof(std::uint32_t);
        break;
    case nominal_sample_rate_property:
        size = sizeof(double);
        writable = true;
        break;
    case available_sample_rates_property:
        size = sizeof(double) * 2U;
        break;
    case buffer_frame_size_property:
        size = sizeof(std::uint32_t);
        writable = true;
        break;
    case volume_scalar_property:
        size = sizeof(float);
        writable = true;
        break;
    case device_is_running_property:
        size = sizeof(std::uint32_t);
        break;
    default:
        log_property(call, "get-info", property, unsupported_property);
        call.set_return(unsupported_property);
        return;
    }
    {
        const auto written =
            call.write32(call.argument(4), size) &&
            (call.argument(5) == 0 ||
                call.memory().write8(call.argument(5), writable));
        call.set_return(written ? 0U : unsupported_property);
    }
}

void CoreAudioHle::device_property(UserlandHleCall& call)
{
    const auto* device = find_device(call.argument(0));
    if (device == nullptr) {
        call.resume_original_persistently();
        return;
    }
    const auto property = call.argument(3);
    if (property == device_streams_property) {
        // The legacy API scopes each device's stream list using isInput.
        if ((call.argument(2) != 0) != device->input) {
            const std::array<std::byte, 0> empty { };
            call.set_return(write_sized_data(
                                call, call.argument(4), call.argument(5), empty)
                                ? 0U
                                : unsupported_property);
            return;
        }
        std::array<std::byte, sizeof(std::uint32_t)> data { };
        store32(data, 0, device->stream);
        call.set_return(
            write_sized_data(call, call.argument(4), call.argument(5), data)
                ? 0U
                : unsupported_property);
        return;
    }
    if (property == device_name_property) {
        const auto capacity =
            call.memory().read32(call.argument(4)).value_or(0);
        const auto required =
            static_cast<std::uint32_t>(device->name.size() + 1U);
        if (capacity < required ||
            !call.memory().copy_in(call.argument(5),
                std::as_bytes(std::span { device->name.data(), required })) ||
            !call.write32(call.argument(4), required)) {
            call.set_return(unsupported_property);
            return;
        }
        call.set_return(0);
        return;
    }
    if (property == nominal_sample_rate_property) {
        std::array<std::byte, sizeof(double)> data { };
        store64(data, 0,
            std::bit_cast<std::uint64_t>(
                device_sample_rate(device->identifier)));
        call.set_return(
            write_sized_data(call, call.argument(4), call.argument(5), data)
                ? 0U
                : unsupported_property);
        return;
    }
    if (property == available_sample_rates_property) {
        const auto data =
            sample_rate_range(device_sample_rate(device->identifier));
        call.set_return(
            write_sized_data(call, call.argument(4), call.argument(5), data)
                ? 0U
                : unsupported_property);
        return;
    }
    if (property == buffer_frame_size_property) {
        std::array<std::byte, sizeof(std::uint32_t)> data { };
        store32(data, 0, buffer_frame_size_);
        call.set_return(
            write_sized_data(call, call.argument(4), call.argument(5), data)
                ? 0U
                : unsupported_property);
        return;
    }
    if (property == volume_scalar_property) {
        std::array<std::byte, sizeof(float)> data { };
        const auto value = device_volumes_.find(call.argument(0));
        const auto volume =
            value == device_volumes_.end() ? 1.0F : value->second;
        store32(data, 0, std::bit_cast<std::uint32_t>(volume));
        call.set_return(
            write_sized_data(call, call.argument(4), call.argument(5), data)
                ? 0U
                : unsupported_property);
        return;
    }
    if (property == device_is_running_property) {
        const auto registration = io_procs_.find(call.process_id());
        std::array<std::byte, sizeof(std::uint32_t)> data { };
        store32(data, 0,
            registration != io_procs_.end() && registration->second.running
                ? 1U
                : 0U);
        call.set_return(
            write_sized_data(call, call.argument(4), call.argument(5), data)
                ? 0U
                : unsupported_property);
        return;
    }
    log_property(call, "get", property, unsupported_property);
    call.set_return(unsupported_property);
}

void CoreAudioHle::device_set_property(UserlandHleCall& call)
{
    const auto* device = find_device(call.argument(0));
    if (device == nullptr) {
        call.resume_original_persistently();
        return;
    }
    const auto property = call.argument(4);
    if (property == buffer_frame_size_property && call.argument(5) >= 4U) {
        if (const auto value = call.memory().read32(call.argument(6))) {
            buffer_frame_size_ = *value;
        }
    } else if (property == nominal_sample_rate_property &&
               call.argument(5) >= sizeof(double)) {
        if (const auto sample_rate =
                read_double(call.memory(), call.argument(6));
            sample_rate && std::isfinite(*sample_rate) &&
            *sample_rate >= 4'000.0 && *sample_rate <= 192'000.0) {
            stream_formats_[device->identifier] =
                StreamFormatState { *sample_rate,
                    device_channel_count(device->identifier) };
        } else {
            log_property(call, "set", property, parameter_error);
            call.set_return(parameter_error);
            return;
        }
    } else if (property == volume_scalar_property &&
               call.argument(5) >= sizeof(float)) {
        if (const auto encoded = call.memory().read32(call.argument(6))) {
            const auto value = std::bit_cast<float>(*encoded);
            if (std::isfinite(value)) {
                device_volumes_[call.argument(0)] =
                    std::clamp(value, 0.0F, 1.0F);
            }
        }
    }
    log_property(call, "set", property, 0);
    call.set_return(0);
}

void CoreAudioHle::stream_property_info(UserlandHleCall& call)
{
    if (find_stream(call.argument(0)) == nullptr) {
        call.resume_original_persistently();
        return;
    }
    const auto property = call.argument(2);
    std::uint32_t size = 0;
    bool writable = false;
    if (property == physical_format_property) {
        size = stream_format_size;
        writable = true;
    } else if (property == available_physical_formats_property) {
        size = ranged_stream_format_size;
    } else {
        log_property(call, "stream-get-info", property, unsupported_property);
        call.set_return(unsupported_property);
        return;
    }
    const auto written = call.write32(call.argument(3), size) &&
                         (call.argument(4) == 0 ||
                             call.memory().write8(call.argument(4), writable));
    call.set_return(written ? 0U : unsupported_property);
}

void CoreAudioHle::stream_property(UserlandHleCall& call)
{
    const auto* device = find_stream(call.argument(0));
    if (device == nullptr) {
        call.resume_original_persistently();
        return;
    }
    const auto property = call.argument(2);
    if (property == physical_format_property) {
        const auto data = stream_format(device_sample_rate(device->identifier),
            device_channel_count(device->identifier));
        call.set_return(
            write_sized_data(call, call.argument(3), call.argument(4), data)
                ? 0U
                : unsupported_property);
        return;
    }
    if (property == available_physical_formats_property) {
        const auto data =
            ranged_stream_format(device_sample_rate(device->identifier),
                device_channel_count(device->identifier));
        call.set_return(
            write_sized_data(call, call.argument(3), call.argument(4), data)
                ? 0U
                : unsupported_property);
        return;
    }
    log_property(call, "stream-get", property, unsupported_property);
    call.set_return(unsupported_property);
}

void CoreAudioHle::stream_set_property(UserlandHleCall& call)
{
    const auto* device = find_stream(call.argument(0));
    if (device == nullptr) {
        call.resume_original_persistently();
        return;
    }
    const auto property = call.argument(3);
    if (property != physical_format_property) {
        log_property(call, "stream-set", property, unsupported_property);
        call.set_return(unsupported_property);
        return;
    }
    if (call.argument(4) < stream_format_size || call.argument(5) == 0) {
        call.set_return(parameter_error);
        return;
    }
    const auto address = call.argument(5);
    const auto sample_rate = read_double(call.memory(), address);
    const auto format = call.memory().read32(address + 8U);
    const auto flags = call.memory().read32(address + 12U);
    const auto bytes_per_packet = call.memory().read32(address + 16U);
    const auto frames_per_packet = call.memory().read32(address + 20U);
    const auto bytes_per_frame = call.memory().read32(address + 24U);
    const auto channels = call.memory().read32(address + 28U);
    const auto bits_per_channel = call.memory().read32(address + 32U);
    const auto valid =
        sample_rate && format && flags && bytes_per_packet &&
        frames_per_packet && bytes_per_frame && channels && bits_per_channel &&
        std::isfinite(*sample_rate) && *sample_rate >= 4'000.0 &&
        *sample_rate <= 192'000.0 && *format == linear_pcm_format &&
        (*flags & linear_pcm_flags) == linear_pcm_flags && *channels >= 1U &&
        *channels <= 8U && *bits_per_channel == 16U &&
        *frames_per_packet != 0U &&
        *bytes_per_frame == *channels * sizeof(std::int16_t) &&
        *bytes_per_packet == *bytes_per_frame * *frames_per_packet;
    if (!valid) {
        call.output().line("[coreaudio-device] stream-format pid=" +
                           std::to_string(call.process_id()) +
                           " device=" + std::to_string(device->identifier) +
                           " status=unsupported");
        call.set_return(unsupported_property);
        return;
    }
    stream_formats_[device->identifier] =
        StreamFormatState { *sample_rate, *channels };
    call.output().line("[coreaudio-device] stream-format pid=" +
                       std::to_string(call.process_id()) +
                       " device=" + std::to_string(device->identifier) +
                       " rate=" + std::to_string(*sample_rate) +
                       " channels=" + std::to_string(*channels) + " bits=" +
                       std::to_string(*bits_per_channel) + " status=0");
    call.set_return(0);
}

void CoreAudioHle::object_property(UserlandHleCall& call)
{
    const auto object = call.argument(0);
    const auto property = call.memory().read32(call.argument(1)).value_or(0);
    if (!find_device(object)) {
        const auto size = call.argument(4);
        const auto buffer = call.argument(5);
        // VirtualAudio enumerates the physical devices during the first
        // system lookup. Remember the native ID assigned to the built-in
        // codec in this HAL instance, including during a nested lookup.
        if (object && property == device_uid_property && buffer) {
            call.resume_original_persistently(
                [this, object, size, buffer](UserlandHleCall& done) {
                    const auto& memory = done.memory();
                    if (!done.argument(0) && memory.read32(size) == 4U &&
                        matches_uid(
                            memory, memory.read32(buffer).value_or(0), "Codec"))
                        codec_device_ = object;
                });
            return;
        }
        // Some HALs publish the physical codec but return kAudioObjectUnknown
        // for the virtual endpoint. Prefer any route the firmware resolves.
        if (object == system_object && buffer &&
            (property == default_output_property ||
                property == device_for_uid_property)) {
            call.resume_original_persistently([this, property, size, buffer](
                                                  UserlandHleCall& done) {
                if (done.argument(0) || !codec_device_)
                    return;
                const auto& memory = done.memory();
                const bool translate = property == device_for_uid_property;
                if (memory.read32(size) != (translate ? 16U : 4U))
                    return;
                const auto output =
                    translate ? virtual_device_output(memory, buffer) : buffer;
                if (!output || memory.read32(output) != 0U)
                    return;
                if (!done.write32(output, codec_device_)) {
                    done.set_return(parameter_error);
                    return;
                }
                fallback_output_device_ = codec_device_;
            });
            return;
        }
        call.resume_original_persistently();
        return;
    }
    if (property == jack_connected_property) {
        std::array<std::byte, sizeof(std::uint32_t)> data { };
        store32(data, 0, 0); // The emulator has no wired headset attached.
        call.set_return(
            write_sized_data(call, call.argument(4), call.argument(5), data)
                ? 0U
                : parameter_error);
        return;
    }
    if (is_boolean_hardware_control(property)) {
        std::array<std::byte, sizeof(std::uint32_t)> data { };
        const auto key =
            (static_cast<std::uint64_t>(call.argument(0)) << 32U) | property;
        store32(data, 0, hardware_control_states_[key]);
        call.set_return(
            write_sized_data(call, call.argument(4), call.argument(5), data)
                ? 0U
                : parameter_error);
        return;
    }
    log_property(call, "object-get", property, unsupported_property);
    call.set_return(unsupported_property);
}

void CoreAudioHle::object_set_property(UserlandHleCall& call)
{
    if (find_device(call.argument(0)) == nullptr) {
        call.resume_original_persistently();
        return;
    }
    const auto property = call.memory().read32(call.argument(1)).value_or(0);
    if (is_boolean_hardware_control(property) &&
        call.argument(4) >= sizeof(std::uint32_t)) {
        const auto value = call.memory().read32(call.argument(5));
        if (value) {
            const auto key =
                (static_cast<std::uint64_t>(call.argument(0)) << 32U) |
                property;
            hardware_control_states_[key] = *value != 0 ? 1U : 0U;
            log_property(call, "control-set", property, 0);
            call.set_return(0);
            return;
        }
    }
    log_property(call, "object-set", property, unsupported_property);
    call.set_return(unsupported_property);
}

void CoreAudioHle::property_listener(UserlandHleCall& call)
{
    // The adapter owns only its synthetic compatibility objects. Listeners for
    // the firmware HAL's object tree must remain native: plug-ins use the
    // system object's initialization transition to perform their deferred
    // setup.
    if (find_device(call.argument(0)) == nullptr &&
        find_stream(call.argument(0)) == nullptr) {
        call.resume_original_persistently();
        return;
    }
    call.set_return(0);
}

void CoreAudioHle::create_native_io_proc(UserlandHleCall& call)
{
    const auto device = call.argument(0);
    const auto callback = call.argument(1);
    const auto client_data = call.argument(2);
    const auto output_id = call.argument(3);
    if (callback == 0 || output_id == 0) {
        call.set_return(parameter_error);
        return;
    }
    // The physical codec lacks the virtual device's IOProc registration.
    // Supply an opaque handle for that fallback only. Format queries still
    // use the native stream, and other HAL devices own their registrations.
    if (!host_owns_io_proc(device, fallback_output_device_)) {
        call.resume_original_persistently(
            [this, device, callback, client_data, output_id](
                UserlandHleCall& completed) {
                if (completed.argument(0) != 0)
                    return;
                const auto io_proc_id =
                    completed.memory().read32(output_id).value_or(0);
                if (io_proc_id != 0)
                    record_native_io_proc(completed, device, callback,
                        client_data, io_proc_id);
            });
        return;
    }
    auto io_proc_id = next_native_io_proc_id_++;
    if (io_proc_id == 0)
        io_proc_id = next_native_io_proc_id_++;
    if (!call.write32(output_id, io_proc_id)) {
        call.set_return(parameter_error);
        return;
    }
    record_native_io_proc(call, device, callback, client_data, io_proc_id);
    call.set_return(0);
}

void CoreAudioHle::record_native_io_proc(UserlandHleCall& call,
    std::uint32_t device, std::uint32_t callback, std::uint32_t client_data,
    std::uint32_t io_proc_id)
{
    IoProcRegistration registration;
    registration.native = true;
    registration.process_id = call.process_id();
    registration.io_proc_id = io_proc_id;
    registration.device = device;
    registration.callback = callback;
    registration.client_data = client_data;
    registration.memory = &call.memory();
    registration.output = &call.output();
    auto key = io_proc_id;
    while (!key || native_io_procs_.contains(key))
        key = next_native_io_proc_id_++;
    native_io_procs_.emplace(key, std::move(registration));
    call.output().line("[coreaudio-device] native-io-proc create pid=" +
                       std::to_string(call.process_id()) +
                       " device=" + std::to_string(device) +
                       " id=" + std::to_string(io_proc_id));
}

void CoreAudioHle::destroy_native_io_proc(UserlandHleCall& call)
{
    dispose_native_io_proc(call, call.argument(1),
        !host_owns_io_proc(call.argument(0), fallback_output_device_));
}

void CoreAudioHle::dispose_native_io_proc(
    UserlandHleCall& call, std::uint32_t io_proc_id, bool use_native_api)
{
    const auto process_id = call.process_id();
    const auto record = find_native_io_proc(
        native_io_procs_, process_id, call.argument(0), io_proc_id);
    if (record == native_io_procs_.end()) {
        if (use_native_api)
            call.resume_original_persistently();
        else
            call.set_return(parameter_error);
        return;
    }
    const auto key = record->first;
    auto* registration = &record->second;
    if (registration->disposing ||
        (registration->in_flight &&
            registration->processor == call.cpu().processor_id())) {
        call.set_return(parameter_error);
        return;
    }
    if (registration->starting) {
        call.suspend_until(
            [this, process_id, key] {
                const auto* state = find_io_proc(process_id, true, key);
                return state == nullptr || !state->starting;
            },
            [this, io_proc_id, use_native_api](UserlandHleCall& completed) {
                dispose_native_io_proc(completed, io_proc_id, use_native_api);
            });
        return;
    }
    registration->disposing = true;
    const auto was_running = registration->running;
    stop_io_proc(call, *registration,
        [this, key, use_native_api, was_running](UserlandHleCall& stopped) {
            if (!use_native_api) {
                native_io_procs_.erase(key);
                stopped.set_return(0);
                return;
            }
            stopped.resume_original_persistently(
                [this, key, was_running](UserlandHleCall& completed) {
                    const auto found = native_io_procs_.find(key);
                    if (found == native_io_procs_.end())
                        return;
                    if (completed.argument(0) == 0) {
                        const auto retired = found->second.device;
                        native_io_procs_.erase(found);
                        // VirtualAudio replaces hardware IOProcs while the
                        // aggregate device keeps its original callback and
                        // clock. Both stream formats and the period can change.
                        for (auto& [live_key, live] : native_io_procs_) {
                            if (live.process_id != completed.process_id() ||
                                live.device == retired || !live.running ||
                                !live.layout.channel_count || live.starting ||
                                live.disposing)
                                continue;
                            return query_native_io_format(
                                completed, live_key, { });
                        }
                    } else {
                        found->second.running = was_running;
                        found->second.disposing = false;
                        if (was_running)
                            note_schedule_change();
                    }
                });
        });
}

void CoreAudioHle::start_native_io_at_time(UserlandHleCall& call)
{
    // The first-generation HAL's start-at-time path is equivalent to an
    // immediate start when no hardware clock is present. Reuse the same
    // registration and callback buffer setup as AudioDeviceStart.
    start_io(call);
}

bool CoreAudioHle::prepare_callback_thread(
    UserlandHleCall& call, IoProcRegistration& registration)
{
    if (registration.stack == 0)
        registration.stack = call.allocate_data(callback_stack_size, 16U);
    if (registration.stack == 0)
        return false;
    if (registration.processor)
        return true;

    const auto layout = callback_thread_layout_();
    const auto inherited_pointer = call.cpu().cthread_self();
    registration.thread_r9 = call.cpu().registers()[9];
    if (!layout || layout->tsd_offset == 0) {
        registration.cthread_self = inherited_pointer;
        return true;
    }
    if (layout->tsd_offset >= layout->pthread_size ||
        layout->pthread_size - layout->tsd_offset < sizeof(std::uint32_t))
        return false;

    // The thread that starts an IOProc can exit during playback. Keep the
    // scheduler-owned thread's storage and its pthread_self slot independent,
    // including the unwind state that libSystem keeps in thread-local storage.
    if (registration.pthread_storage == 0)
        registration.pthread_storage =
            call.allocate_data(layout->pthread_size, 16U);
    if (registration.pthread_storage == 0)
        return false;
    const auto storage = registration.pthread_storage;
    const auto tsd_address = storage + layout->tsd_offset;
    const std::vector<std::byte> empty_storage(layout->pthread_size);
    if (!call.memory().copy_in(storage, empty_storage) ||
        !call.write32(tsd_address, storage))
        return false;
    registration.cthread_self = tsd_address;

    const auto previous_tsd = inherited_pointer.value_or(0) & ~3U;
    if (previous_tsd >= layout->tsd_offset) {
        const auto previous_storage = previous_tsd - layout->tsd_offset;
        const auto register_r9 = registration.thread_r9;
        if (register_r9 >= previous_storage &&
            register_r9 - previous_storage < layout->pthread_size)
            registration.thread_r9 = storage + (register_r9 - previous_storage);
    }
    return true;
}

void CoreAudioHle::add_io_proc(UserlandHleCall& call)
{
    const auto device_id = call.argument(0);
    if (find_device(device_id) == nullptr) {
        const auto callback = call.argument(1);
        const auto client_data = call.argument(2);
        call.resume_original_persistently(
            [this, device_id, callback, client_data](UserlandHleCall& completed) {
                if (completed.argument(0) == 0)
                    record_native_io_proc(completed, device_id, callback,
                        client_data, callback);
            });
        return;
    }
    if (call.argument(1) == 0) {
        call.set_return(parameter_error);
        return;
    }
    if (auto* previous = find_io_proc(call.process_id(), false, 0)) {
        if (previous->disposing ||
            (previous->in_flight &&
                previous->processor == call.cpu().processor_id())) {
            call.set_return(parameter_error);
            return;
        }
        if (previous->in_flight) {
            previous->disposing = true;
            stop_io_proc(call, *previous, [this](UserlandHleCall& stopped) {
                io_procs_.erase(stopped.process_id());
                add_io_proc(stopped);
            });
            return;
        }
        retire_io_proc_thread(*previous);
    }
    IoProcRegistration registration;
    registration.process_id = call.process_id();
    registration.callback = call.argument(1);
    registration.client_data = call.argument(2);
    registration.device = call.argument(0);
    registration.memory = &call.memory();
    registration.output = &call.output();
    io_procs_[call.process_id()] = registration;
    call.output().line("[coreaudio-device] io-proc add pid=" +
                       std::to_string(call.process_id()) +
                       " device=" + std::to_string(call.argument(0)));
    call.set_return(0);
}

void CoreAudioHle::remove_io_proc(UserlandHleCall& call)
{
    const auto registration = io_procs_.find(call.process_id());
    if (find_device(call.argument(0)) == nullptr) {
        dispose_native_io_proc(call, call.argument(1), true);
        return;
    }
    if (registration == io_procs_.end() ||
        registration->second.callback != call.argument(1) ||
        registration->second.disposing ||
        (registration->second.in_flight &&
            registration->second.processor == call.cpu().processor_id())) {
        call.set_return(parameter_error);
        return;
    }
    call.output().line("[coreaudio-device] io-proc remove pid=" +
                       std::to_string(call.process_id()) + " callbacks=" +
                       std::to_string(registration->second.callback_count));
    registration->second.disposing = true;
    stop_io_proc(call, registration->second, [this](UserlandHleCall& stopped) {
        io_procs_.erase(stopped.process_id());
        stopped.set_return(0);
    });
}

void CoreAudioHle::start_io(UserlandHleCall& call)
{
    const auto device_id = call.argument(0);
    if (find_device(device_id) == nullptr) {
        start_native_io(call);
        return;
    }
    const auto registration = io_procs_.find(call.process_id());
    if (registration == io_procs_.end() ||
        registration->second.callback != call.argument(1) ||
        registration->second.disposing ||
        buffer_frame_size_ == 0 ||
        buffer_frame_size_ > maximum_buffer_frame_size) {
        call.set_return(parameter_error);
        return;
    }
    auto& state = registration->second;
    if (state.running) {
        call.set_return(0);
        return;
    }
    if (state.in_flight) {
        if (state.processor == call.cpu().processor_id()) {
            call.set_return(parameter_error);
            return;
        }
        call.suspend_until(
            [this, process_id = call.process_id()] {
                const auto* previous = find_io_proc(process_id, false, 0);
                return previous == nullptr || !previous->in_flight;
            },
            [this](UserlandHleCall& completed) { start_io(completed); });
        return;
    }
    const auto* device = find_device(state.device);
    const auto sample_bytes =
        device == nullptr
            ? 0U
            : buffer_frame_size_ * device_channel_count(device->identifier) *
                  static_cast<std::uint32_t>(sizeof(std::int16_t));
    if (state.callback_return == 0) {
        state.callback_return =
            registry_.prepare_thread_callback_return(call.cpu()).value_or(0);
    }
    if (state.timestamp == 0)
        state.timestamp = call.allocate_data(audio_timestamp_size, 8U);
    if (state.output_buffers == 0)
        state.output_buffers = call.allocate_data(audio_buffer_list_size, 4U);
    if (state.layout.output_samples == 0 ||
        state.layout.output_sample_bytes != sample_bytes) {
        state.layout.output_samples = call.allocate_data(sample_bytes, 16U);
        state.layout.output_sample_bytes = sample_bytes;
        state.zero_output_samples.assign(sample_bytes, std::byte { });
        state.captured_output_samples.resize(sample_bytes);
    }
    if (state.callback_return == 0 || state.timestamp == 0 ||
        state.output_buffers == 0 || state.layout.output_samples == 0 ||
        !prepare_callback_thread(call, state)) {
        call.set_return(parameter_error);
        return;
    }
    if (service_)
        service_->prepare_output();
    state.running = true;
    state.in_flight = false;
    state.next_deadline = 0;
    note_schedule_change();
    state.sample_time = 0;
    state.callback_count = 0;
    state.peak_since_report = 0;
    state.missed_periods = 0;
    state.max_lateness_since_report = 0;
    if (service_ && device != nullptr)
        service_->observe_service_output_stop_mode(device->stop_mode);
    call.output().line(
        "[coreaudio-device] io-proc start pid=" +
        std::to_string(call.process_id()) +
        " frames=" + std::to_string(buffer_frame_size_) +
        " bytes=" + std::to_string(sample_bytes) + " rate=" +
        std::to_string(device_sample_rate(device->identifier)) + " channels=" +
        std::to_string(device_channel_count(device->identifier)));
    call.set_return(0);
}

void CoreAudioHle::stop_io(UserlandHleCall& call)
{
    const auto device_id = call.argument(0);
    if (find_device(device_id) == nullptr) {
        trace_native_io_entry(call);
        const auto registration = find_native_io_proc(native_io_procs_,
            call.process_id(), device_id, call.argument(1), true);
        if (registration == native_io_procs_.end() ||
            registration->second.disposing) {
            set_native_io_result(call, parameter_error);
            return;
        }
        if (registration->second.starting) {
            call.suspend_until(
                [this, process_id = call.process_id(), io_proc_id = registration->first] {
                    const auto* state = find_io_proc(process_id, true, io_proc_id);
                    return state == nullptr || !state->starting;
                },
                [this](UserlandHleCall& completed) { stop_io(completed); });
            return;
        }
        call.output().line("[coreaudio-device] native-io-proc stop pid=" +
                           std::to_string(call.process_id()) + " id=" +
                           std::to_string(call.argument(1)) + " callbacks=" +
                           std::to_string(registration->second.callback_count));
        stop_io_proc(call, registration->second, [](UserlandHleCall& stopped) {
            set_native_io_result(stopped, 0);
        });
        return;
    }
    const auto registration = io_procs_.find(call.process_id());
    if (registration == io_procs_.end() ||
        registration->second.callback != call.argument(1)) {
        call.set_return(parameter_error);
        return;
    }
    call.output().line("[coreaudio-device] io-proc stop pid=" +
                       std::to_string(call.process_id()) + " callbacks=" +
                       std::to_string(registration->second.callback_count));
    stop_io_proc(call, registration->second,
        [](UserlandHleCall& stopped) { stopped.set_return(0); });
}

} // namespace ilemu
