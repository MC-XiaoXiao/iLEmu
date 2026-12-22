// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Configure host-scheduled IOProcs from the firmware HAL's stream formats.

#include "media/core_audio_hle.hpp"
#include "media/audio.hpp"
#include "media/audio_output_gain.hpp"
#include "native_io_trace.hpp"

#include "foundation/address_space.hpp"
#include "foundation/cpu.hpp"
#include "foundation/output.hpp"
#include "foundation/userland_hle.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

namespace ilemu {
namespace {
    constexpr std::uint32_t parameter_error = 0xffffffce;
    constexpr std::uint32_t unsupported_format = 0x666d743f; // 'fmt?'
    constexpr std::uint32_t stream_format_size = 40;
    constexpr std::uint32_t non_mixable = 1U << 6U;
    constexpr std::uint32_t audio_timestamp_size = 64;
    constexpr std::uint32_t max_channels = 32;
    constexpr std::uint32_t maximum_buffer_frame_size = 16384;
    constexpr std::uint32_t device_streams_property = 0x73746d23U; // stm#
    constexpr std::uint32_t stream_format_property = 0x73666d74U; // sfmt
    constexpr std::uint32_t frame_size_property = 0x6673697aU; // fsiz
    constexpr std::uint32_t global_scope = 0x676c6f62U; // glob
    constexpr std::uint32_t input_scope = 0x696e7074U; // inpt
    constexpr std::uint32_t output_scope = 0x6f757470U; // outp

    std::uint32_t input_plane_offset(std::uint32_t planes)
    {
        // The input AudioBufferList and its aligned PCM planes share a block.
        return (4U + planes * 12U + 15U) & ~15U;
    }

    bool trace_native_audio()
    {
        static const bool enabled = [] {
            const auto* value = std::getenv("ILEMU_TRACE_NATIVE_AUDIO");
            return value && std::string_view { value } == "1";
        }();
        return enabled;
    }
}

void trace_native_io_entry(UserlandHleCall& call)
{
    if (!trace_native_audio())
        return;
    call.output().line("[native-audio-trace] entry pid=" +
                       std::to_string(call.process_id()) + " cpu=" +
                       std::to_string(call.cpu().processor_id()) + " symbol=" +
                       std::string { call.symbol() } + " lr=" +
                       std::to_string(call.cpu().registers()[14]) + " r0=" +
                       std::to_string(call.argument(0)) + " r1=" +
                       std::to_string(call.argument(1)) + " r2=" +
                       std::to_string(call.argument(2)));
}

void set_native_io_result(UserlandHleCall& call, std::uint32_t result)
{
    if (trace_native_audio()) {
        call.output().line("[native-audio-trace] result pid=" +
                           std::to_string(call.process_id()) + " cpu=" +
                           std::to_string(call.cpu().processor_id()) +
                           " lr=" + std::to_string(call.cpu().registers()[14]) +
                           " r0=" +
                           std::to_string(call.argument(0)) + " r1=" +
                           std::to_string(call.argument(1)) + " status=" +
                           std::to_string(std::bit_cast<std::int32_t>(result)));
    }
    call.set_return(result);
}

void CoreAudioHle::start_native_io(UserlandHleCall& call)
{
    trace_native_io_entry(call);
    const auto found = find_native_io_proc(native_io_procs_, call.process_id(),
        call.argument(0), call.argument(1), true);
    if (found == native_io_procs_.end() || found->second.disposing) {
        set_native_io_result(call, parameter_error);
        return;
    }
    auto& state = found->second;
    if (state.running && state.starting) {
        set_native_io_result(call, 0);
        return;
    }
    if (!state.running && (state.starting || state.in_flight)) {
        if (state.processor == call.cpu().processor_id()) {
            set_native_io_result(call, parameter_error);
            return;
        }
        call.suspend_until(
            [this, process_id = call.process_id(), io_proc_id = found->first] {
                const auto* previous = find_io_proc(process_id, true, io_proc_id);
                return previous == nullptr || previous->running ||
                       (!previous->starting && !previous->in_flight);
            },
            [this](UserlandHleCall& completed) { start_native_io(completed); });
        return;
    }
    // VirtualAudio can restart a live aggregate IOProc with different
    // stream formats and a different period. Query a complete new layout.
    query_native_io_format(call, found->first, { });
}

void CoreAudioHle::finish_native_io_start(UserlandHleCall& call,
    std::uint32_t io_proc_id, std::uint32_t result)
{
    if (auto* state = find_io_proc(call.process_id(), true, io_proc_id)) {
        state->starting = false;
        // An optional route refresh must preserve the HAL operation that
        // triggered it, even if the route disappeared during the query.
        if (state->running)
            result = 0;
        note_schedule_change();
    }
    set_native_io_result(call, result);
}

void CoreAudioHle::query_native_io_format(UserlandHleCall& call,
    std::uint32_t io_proc_id, IoProcLayout format, NativeFormatQuery query,
    std::uint32_t stream)
{
    const bool frame_count = query == NativeFormatQuery::FrameCount;
    const bool stream_list = query == NativeFormatQuery::OutputStream ||
                             query == NativeFormatQuery::InputStream;
    const bool input = query == NativeFormatQuery::InputStream ||
                       query == NativeFormatQuery::InputFormat;
    auto& state = native_io_procs_.at(io_proc_id);
    if (query == NativeFormatQuery::OutputStream) {
        // Let an outstanding callback finish, but do not submit another
        // old-format buffer while the HAL is negotiating the new route.
        state.starting = true;
        if (state.running)
            note_schedule_change();
    }
    if (state.format_query == 0)
        state.format_query = call.allocate_data(stream_format_size + 16U, 8U);
    const auto data = state.format_query;
    const auto size = data + stream_format_size;
    const auto property_address = size + 4U;
    const auto property = frame_count ? frame_size_property
                          : stream_list ? device_streams_property
                                        : stream_format_property;
    const auto scope = !stream_list ? global_scope
                       : input      ? input_scope
                                    : output_scope;
    const auto saved = call.cpu().registers();
    if (data == 0 ||
        !call.write32(size, frame_count ? 4U : stream_format_size) ||
        !call.write32(property_address, property) ||
        !call.write32(property_address + 4U, scope) ||
        !call.write32(property_address + 8U, 0U) ||
        !call.write32(saved[13] - 8U, size) ||
        !call.write32(saved[13] - 4U, data)) {
        finish_native_io_start(call, io_proc_id, parameter_error);
        return;
    }
    auto& registers = call.cpu().registers();
    registers[13] -= 8U;
    registers[0] = stream_list || frame_count ? state.device : stream;
    registers[1] = property_address;
    registers[2] = 0U;
    registers[3] = 0U;
    if (!call.call_guest_function("_AudioObjectGetPropertyData",
            [this, io_proc_id, input, stream_list, frame_count, data, size,
                saved, format](UserlandHleCall& completed) mutable {
                const auto result = completed.argument(0);
                completed.cpu().registers() = saved;
                const auto found = native_io_procs_.find(io_proc_id);
                if (found == native_io_procs_.end()) {
                    finish_native_io_start(
                        completed, io_proc_id, parameter_error);
                    return;
                }
                const auto& state = found->second;
                auto& memory = completed.memory();
                const auto next = [&](NativeFormatQuery step,
                                      std::uint32_t id = 0) {
                    query_native_io_format(
                        completed, io_proc_id, format, step, id);
                };
                // A missing scope is normal on a unidirectional device.
                // Optional input must never prevent an existing output from
                // starting. A device with neither stream cannot be clocked.
                const auto unavailable = [&](std::uint32_t status) {
                    if (!input && state.running && state.layout.channel_count)
                        return finish_native_io_start(completed, io_proc_id, 0);
                    if (stream_list && !input)
                        return next(NativeFormatQuery::InputStream);
                    if (input && format.channel_count)
                        return next(NativeFormatQuery::FrameCount);
                    finish_native_io_start(completed, io_proc_id, status);
                };
                if (result != 0)
                    return unavailable(result);
                if (stream_list) {
                    const auto id = memory.read32(data).value_or(0);
                    if (memory.read32(size) != 4U || id == 0)
                        return unavailable(unsupported_format);
                    return next(input ? NativeFormatQuery::InputFormat
                                      : NativeFormatQuery::OutputFormat,
                        id);
                }
                if (frame_count) {
                    const auto frames = memory.read32(data).value_or(0);
                    if (memory.read32(size).value_or(0) < 4U || frames == 0 ||
                        frames > maximum_buffer_frame_size) {
                        finish_native_io_start(
                            completed, io_proc_id, parameter_error);
                        return;
                    }
                    format.buffer_frame_size = frames;
                    configure_native_io(completed, io_proc_id, format);
                    return;
                }
                const auto rate =
                    std::bit_cast<double>(memory.read64(data).value_or(0));
                const auto tag = memory.read32(data + 8U).value_or(0);
                const auto flags = memory.read32(data + 12U).value_or(0);
                const auto packet_bytes = memory.read32(data + 16U).value_or(0);
                const auto packet_frames =
                    memory.read32(data + 20U).value_or(0);
                const auto frame_bytes = memory.read32(data + 24U).value_or(0);
                const auto channels = memory.read32(data + 28U).value_or(0);
                const auto bits = memory.read32(data + 32U).value_or(0);
                const auto sample_format =
                    PcmSampleFormat::from_lpcm(flags, bits);
                const bool planar = (flags & 32U) != 0;
                const auto channels_per_buffer = planar ? 1U : channels;
                if (memory.read32(size).value_or(0) < stream_format_size ||
                    !std::isfinite(rate) || rate < 4000.0 || rate > 192000.0 ||
                    tag != 0x6c70636dU || !sample_format || channels == 0 ||
                    channels > max_channels || packet_frames != 1U ||
                    frame_bytes != channels_per_buffer * (bits / 8U) ||
                    packet_bytes != frame_bytes) {
                    return unavailable(unsupported_format);
                }
                const auto sample_rate =
                    static_cast<std::uint32_t>(std::llround(rate));
                if (input) {
                    // A non-mixable stream can take over a duplex port while
                    // the inactive scope still advertises its previous rate.
                    const bool different_rates = format.channel_count &&
                                                 format.sample_rate != sample_rate;
                    if (different_rates) {
                        if (state.running || !(flags & non_mixable))
                            return unavailable(unsupported_format);
                        format.channel_count = 0;
                    }
                    format.sample_rate = sample_rate;
                    format.input.format = *sample_format;
                    format.input.channels = channels;
                    format.input.planes = planar ? channels : 1U;
                    format.input.frame_bytes = frame_bytes;
                    return next(NativeFormatQuery::FrameCount);
                }
                format.sample_rate = sample_rate;
                format.channel_count = channels;
                format.output_planes = planar ? channels : 1U;
                format.sample_format = *sample_format;
                next(NativeFormatQuery::InputStream);
            })) {
        call.cpu().registers() = saved;
        finish_native_io_start(call, io_proc_id, unsupported_format);
    }
}

void CoreAudioHle::configure_native_io(
    UserlandHleCall& call, std::uint32_t io_proc_id, IoProcLayout format)
{
    auto& state = native_io_procs_.at(io_proc_id);
    const auto& previous =
        state.pending_layout ? *state.pending_layout : state.layout;
    // Keep the guest allocations across route changes, even when a scope
    // temporarily disappears or the device switches to a smaller period.
    auto& input = format.input;
    input.address = previous.input.address;
    input.capacity = previous.input.capacity;
    if (input.channels) {
        const auto offset = input_plane_offset(input.planes);
        const auto plane_bytes = format.buffer_frame_size * input.frame_bytes;
        const auto size = offset + input.planes * plane_bytes;
        if (size > input.capacity) {
            input.address = call.allocate_data(size, 16U);
            input.capacity = size;
        }
    }
    format.output_samples = previous.output_samples;
    format.output_capacity = previous.output_capacity;
    const auto sample_bytes = format.buffer_frame_size * format.channel_count *
                              format.sample_format.bytes_per_sample();
    format.output_sample_bytes = sample_bytes;
    if (sample_bytes && !state.output_buffers)
        state.output_buffers = call.allocate_data(4U + 12U * max_channels, 4U);
    if (sample_bytes > format.output_capacity) {
        format.output_samples = call.allocate_data(sample_bytes, 16U);
        format.output_capacity = sample_bytes;
    }
    if (state.callback_return == 0)
        state.callback_return =
            registry_.prepare_thread_callback_return(call.cpu()).value_or(0);
    if (state.timestamp == 0)
        state.timestamp = call.allocate_data(audio_timestamp_size, 8U);
    if (state.callback_return == 0 || state.timestamp == 0 ||
        (sample_bytes && (!state.output_buffers || !format.output_samples)) ||
        (input.channels && !input.address) ||
        (!state.running && !prepare_callback_thread(call, state))) {
        finish_native_io_start(call, io_proc_id, parameter_error);
        return;
    }
    const bool begin_output =
        sample_bytes && (!state.running || !previous.output_sample_bytes);
    state.pending_layout = format;
    if (!state.in_flight)
        apply_native_io_layout(state);
    if (begin_output && service_)
        service_->prepare_output();
    if (begin_output && output_gain_)
        output_gain_->begin_stream();
    const bool refresh = state.running;
    if (!refresh) {
        state.input_queued = false;
        state.running = true;
        state.next_deadline = 0;
        state.sample_time = 0;
        state.callback_count = 0;
        state.peak_since_report = 0;
        state.missed_periods = 0;
        state.max_lateness_since_report = 0;
    }
    call.output().line(std::string { "[coreaudio-device] native-io-proc " } +
                       (refresh ? "refresh" : "start") +
                       " pid=" + std::to_string(call.process_id()) +
                       " device=" + std::to_string(state.device) +
                       " id=" + std::to_string(state.io_proc_id) +
                       " frames=" + std::to_string(format.buffer_frame_size) +
                       " bytes=" + std::to_string(sample_bytes) +
                       " rate=" + std::to_string(format.sample_rate) +
                       " channels=" + std::to_string(format.channel_count) +
                       " input-channels=" + std::to_string(input.channels));
    finish_native_io_start(call, io_proc_id, 0);
}

// A callback must be decoded with the same format and plane strides it
// received. Never replace its layout or scratch storage while it is in flight.
void CoreAudioHle::apply_native_io_layout(IoProcRegistration& state)
{
    state.layout = *state.pending_layout;
    state.pending_layout.reset();
    const auto& layout = state.layout;
    const auto& input = layout.input;
    if (input.channels) {
        const auto plane_bytes = layout.buffer_frame_size * input.frame_bytes;
        const auto offset = input_plane_offset(input.planes);
        state.input_mono.resize(layout.buffer_frame_size);
        state.input_buffers.assign(
            offset + input.planes * plane_bytes, std::byte { });
        const auto store = [&](std::uint32_t index, std::uint32_t value) {
            std::memcpy(
                state.input_buffers.data() + index, &value, sizeof(value));
        };
        store(0, input.planes);
        for (std::uint32_t i = 0; i < input.planes; ++i) {
            store(4U + 12U * i, input.channels / input.planes);
            store(8U + 12U * i, plane_bytes);
            store(12U + 12U * i, input.address + offset + i * plane_bytes);
        }
    }
    state.zero_output_samples.resize(layout.output_sample_bytes);
    state.captured_output_samples.resize(
        layout.output_sample_bytes * (layout.output_planes > 1 ? 2U : 1U));
}

} // namespace ilemu
