// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// The ISP owns buffer queues. Firmware owns the IOSurfaces, the capture
// session, and the association between the image and its metadata.
#include "isp.hpp"
#include "h3.hpp"
#include "h4_metadata.hpp"
#include "wire.hpp"

#include "foundation/address_space.hpp"
#include "foundation/camera_input.hpp"
#include "foundation/output.hpp"
#include "graphics/surface_store.hpp"
#include "kernel/iokit_abi.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "mach/mig_wire_abi.hpp"

#include <algorithm>
#include <deque>
#include <utility>

namespace ilemu::kernel_iokit::camera {
namespace {
    using namespace iokit_abi;
    constexpr std::uint64_t frame_period = 1'000'000'000ULL / 30;
    constexpr std::uint32_t default_rate = 30U << 8; // Q8.8 frames/s
    constexpr std::uint32_t clock_rate = 24'000'000;
    constexpr std::uint32_t image_pool = 1, metadata_pool = 2;
    constexpr std::size_t queue_limit = 64;
    constexpr CameraStreamConfig photo_stream { 1600, 1200, 30 };

    // The ISP clock is independent of mach_absolute_time and wraps at 32 bits.
    std::uint32_t ticks(std::uint64_t ns)
    {
        return static_cast<std::uint32_t>(
            (ns / 125U) * 3U + (ns % 125U) * 3U / 125U);
    }

    struct Mode {
        std::uint16_t width, height;
    };
    // Sensor mode numbers are part of the ISP protocol. Several modes
    // have the same crop but different readout or stabilization settings.
    constexpr Mode imx145_modes[] { { 3264, 2448 }, { 2816, 1584 },
        { 1632, 1224 }, { 1408, 792 }, { 2816, 792 }, { 1408, 792 },
        { 640, 360 }, { 640, 360 }, { 2660, 1496 }, { 2112, 1188 },
        { 1632, 1224 }, { 3264, 2448 } };
    constexpr Mode ov7739_modes[] { { 656, 488 } };
    constexpr Mode imx149_modes[] { { 3264, 2448 }, { 3072, 1728 },
        { 1632, 1224 }, { 1472, 828 }, { 640, 360 }, { 640, 360 },
        { 1632, 1224 }, { 2816, 1584 }, { 3264, 2448 } };
    constexpr Mode ov9760_modes[] { { 1280, 960 }, { 1472, 828 }, { 640, 360 },
        { 640, 360 }, { 1472, 960 } };

    struct Sensor {
        std::uint32_t id;
        std::span<const Mode> modes;
    };
    constexpr std::array standard_sensors { Sensor { 0x145, imx145_modes },
        Sensor { 0x7739, ov7739_modes } };
    constexpr std::array hd_sensors { Sensor { 0x149, imx149_modes },
        Sensor { 0x9760, ov9760_modes } };

    const auto& camera_sensors(const CameraHardwareProfile& profile)
    {
        return profile.sensors == CameraSensorPair::Imx149Ov9760
                   ? hd_sensors
                   : standard_sensors;
    }

    struct Buffer {
        std::uint32_t surface { };
        std::array<std::uint32_t, display_vsync::async_reference_count>
            refs { };
    };

    struct Capture {
        Buffer image;
        std::uint32_t metadata { };
        std::uint32_t sequence { };
        std::uint64_t time { };
        std::uint32_t sensor_id { }, mode { }, focus { };
        std::uint32_t rate { default_rate };
        bool scanning { };
        bool still { };
        Mode dimensions { };
    };

    void complete(KernelSharedState& state, const Capture& frame,
        std::uint32_t result, bool unpaired = false)
    {
        using namespace display_vsync;
        const auto& refs = frame.image.refs;
        const auto port = refs[async_reserved_index];
        if (!state.mach_port_objects.contains(port))
            return;
        // H4 always uses the array callback, even for a single cancelled
        // buffer. With two arguments IOKit would call the legacy ABI.
        const auto count = frame.metadata ? 4U : unpaired ? 3U : 2U;
        const auto size = 68U + count * 4U;
        KernelSharedState::MachMessage message;
        message.destination = port;
        message.bytes.resize(size);
        auto& bytes = message.bytes;
        put(bytes, 0,
            darwin::mig_wire::message_bits(
                darwin::mig_wire::disposition_copy_send));
        put(bytes, 4, size);
        put(bytes, 8, port);
        put(bytes, 20, message_identifier);
        put(bytes, 24, (count + 1U) * 4U);
        put(bytes, 28, async_completion_type);
        for (std::size_t i = 0; i < refs.size(); ++i)
            put(bytes, 32 + 4 * i, refs[i]);
        put(bytes, 64, result);
        put(bytes, 68, static_cast<std::uint32_t>(frame.time >> 32));
        put(bytes, 72, static_cast<std::uint32_t>(frame.time));
        if (count >= 3)
            put(bytes, 76, frame.image.surface);
        if (frame.metadata)
            put(bytes, 80, frame.metadata);
        state.enqueue_mach_message_locked(port, std::move(message));
    }
} // namespace

struct IspClient {
    std::array<std::uint32_t, 2> mode { 2, 0 };
    std::array<std::uint32_t, 2> max_rate { default_rate, default_rate };
    std::uint32_t channel { };
    std::uint32_t sequence { };
    unsigned pending_stills { };
    std::uint64_t last_frame { };
    unsigned generation { };
    bool running { };
    bool paired { };
    bool powered { true };
    bool awaiting_rear_calibration { };
    struct Search {
        std::uint8_t first, target;
        unsigned step { };
    };
    Search search { 128, 128 };
    std::deque<Search> searches;
    std::uint32_t focus { 128 };
    std::deque<Buffer> images, metadata;
    std::shared_ptr<CameraStreamLease> stream;
    std::uint64_t warmup_until { }, next { }, retry { };

    // The capture driver runs above the preview and encoder threads. Once
    // a stream is feeding the scaler, keep at most two unconsumed frames
    // ahead of it. The timeout lets non-preview clients continue after a
    // dropped frame or a detached preview.
    std::deque<std::uint32_t> delivered;
    bool previewing { };
    std::uint64_t preview_deadline { };

    std::uint64_t deadline() const
    {
        auto due = std::max(next, retry);
        if (previewing && delivered.size() >= 2 && !pending_stills)
            due = std::max(due, preview_deadline);
        return due;
    }

    bool ready() const
    {
        return running && !images.empty() && (!paired || !metadata.empty());
    }

    CameraFacing facing() const
    {
        return channel == 0 ? CameraFacing::Back : CameraFacing::Front;
    }

    void start(KernelSharedState& state, std::uint32_t sensor)
    {
        if (running && sensor == channel)
            return;
        stream.reset();
        channel = sensor;
        running = true;
        searches.clear();
        last_frame = 0;
        delivered.clear();
        previewing = false;
        retry = 0;
        next = state.clock.now() + frame_period;
        warmup_until = next + 1'500'000'000ULL;
        if (state.camera_input) {
            // Keep the host stream close to the active sensor aspect ratio.
            // A full-size photo IOSurface still carries a live preview.
            // Negotiate its cadence independently of the still resolution.
            const auto size = camera_sensors(state.camera_profile)[channel]
                                  .modes[mode[channel]];
            const bool wide = size.width * 3 > size.height * 4;
            stream = state.camera_input->acquire_stream(facing(),
                wide ? CameraStreamConfig { 1920, 1080, 30 } : photo_stream);
        }
        state.note_kernel_event_transition();
    }
};

namespace {
    IspClient& client_locked(KernelSharedState& state, std::uint32_t connection)
    {
        auto& ptr = state.iokit_camera_accelerator_connections[connection].isp;
        if (!ptr)
            ptr = std::make_shared<IspClient>();
        return *ptr;
    }
}

void note_isp_transfer_locked(KernelSharedState& state, std::uint32_t source)
{
    for (const auto& [id, connection] :
        state.iokit_camera_accelerator_connections) {
        const auto& isp = connection.isp;
        if (!isp || !isp->running)
            continue;
        auto& frames = isp->delivered;
        const auto consumed = std::find(frames.rbegin(), frames.rend(), source);
        if (consumed == frames.rend())
            continue;
        isp->previewing = true;
        frames.erase(frames.begin(), consumed.base());
        state.note_kernel_event_transition();
    }
}

void abort_isp_locked(KernelSharedState& state, std::uint32_t connection)
{
    const auto it = state.iokit_camera_accelerator_connections.find(connection);
    if (it == state.iokit_camera_accelerator_connections.end() ||
        !it->second.isp)
        return;
    auto& client = *it->second.isp;
    client.running = false;
    client.awaiting_rear_calibration = false;
    ++client.generation;
    client.pending_stills = 0;
    if (auto& h3 = it->second.h3) {
        h3->frames.clear();
        h3->focus_frames = 0;
    }
    client.stream.reset();
    for (const auto& image : client.images) {
        const auto metadata =
            client.metadata.empty() ? 0U : client.metadata.front().surface;
        if (metadata)
            client.metadata.pop_front();
        complete(state, { image, metadata }, iokit_abi::aborted, client.paired);
    }
    for (const auto& metadata : client.metadata)
        complete(state, { metadata }, iokit_abi::aborted, true);
    client.images.clear();
    client.metadata.clear();
    state.note_kernel_event_transition();
}

std::uint32_t queue_h3_frame_locked(KernelSharedState& state,
    std::uint32_t connection, std::uint32_t callback, std::uint32_t refcon,
    std::uint32_t surface, bool front)
{
    const auto port = state.iokit_camera_accelerator_connections[connection]
                          .notification_port;
    if (!callback || !surface || !port ||
        (front && !state.camera_profile.front_present))
        return bad_argument;
    auto& client = client_locked(state, connection);
    if (client.images.size() >= queue_limit)
        return no_memory;
    if (client.running &&
        client.facing() != (front ? CameraFacing::Front : CameraFacing::Back))
        abort_isp_locked(state, connection);
    client.start(state, front ? 1U : 0U);
    std::erase(client.delivered, surface);
    client.images.push_back({ surface, { port, callback, refcon } });
    state.note_kernel_event_transition();
    return success;
}

std::uint32_t request_h3_still_locked(
    KernelSharedState& state, std::uint32_t connection)
{
    auto& client = client_locked(state, connection);
    if (!client.running)
        return bad_argument;
    if (client.pending_stills >= queue_limit)
        return no_memory;
    ++client.pending_stills;
    if (auto& input = state.camera_input) {
        client.last_frame = input->published_frames(client.facing());
        const auto& profile = state.camera_profile;
        const auto front = client.facing() == CameraFacing::Front;
        input->request_still(client.facing(),
            front ? 640U : profile.max_still_width,
            front ? 480U : profile.max_still_height);
    }
    state.note_kernel_event_transition();
    return success;
}

namespace {
    enum class Command : std::uint16_t {
        GetInfo = 3,
        Start = 0x100,
        Stop = 0x101,
        Flush = 0x104,
        GetCurrentMode = 0x105,
        GetMode = 0x106,
        SetMode = 0x107,
        GetChannelInfo = 0x10d,
        SetMaxFrameRate = 0x208,
        SetMinFrameRate = 0x20a,
        GetGainCap = 0x20b,
        GetMaxIntegrationTime = 0x20d,
        CaptureStill = 0x21c,
        GetMinIntegrationTime = 0x22a,
        GetColorTemperature = 0x304,
        SetSearchPositions = 0x406,
        AutoFocus = 0x407,
        SetFocus = 0x702,
        GetFocus = 0x703,
    };

    std::uint32_t send_command(KernelSharedState& state, AddressSpace& memory,
        std::uint32_t connection, IspClient& client,
        std::span<const std::uint64_t> scalars, Output* output)
    {
        if (scalars.size() != 3 || !scalars[0] || scalars[1] < 8 ||
            scalars[1] > 65536 || scalars[2] > 65536)
            return bad_argument;
        const auto length = std::max(scalars[1], scalars[2]);
        if (scalars[0] > (std::uint64_t { 1 } << 32) - length)
            return bad_argument;
        const auto address = static_cast<std::uint32_t>(scalars[0]);
        std::vector<std::byte> packet(length);
        if (!memory.copy_out(address, std::span { packet }.first(scalars[1])))
            return bad_argument;
        const auto opcode = static_cast<Command>(word(packet, 4) & 0xffffU);
        const auto channel = packet.size() >= 12 ? word(packet, 8) : 0U;
        const auto channels = state.camera_profile.front_present ? 2U : 1U;
        const auto& sensors = camera_sensors(state.camera_profile);
        if (output && output->enabled("[iokit-camera]"))
            output->line("[iokit-camera] opcode=" +
                         std::to_string(static_cast<unsigned>(opcode)) +
                         " channel=" + std::to_string(channel) +
                         " length=" + std::to_string(length));
        switch (opcode) {
        case Command::GetInfo:
            if (length < 0x1c)
                return bad_argument;
            put(packet, 8, clock_rate);
            put(packet, 12, channels);
            break;
        case Command::GetChannelInfo:
            if (channel >= sensors.size() || length < 0x7c)
                return bad_argument;
            std::fill(packet.begin() + 12, packet.end(), std::byte { });
            if (channel >= channels)
                break;
            put(packet, 0x20, sensors[channel].id);
            put(packet, 0x60,
                static_cast<std::uint32_t>(sensors[channel].modes.size()));
            put(packet, 0x64, metadata_pool);
            put(packet, 0x68, h4_metadata_bytes);
            put(packet, 0x74, 0xffffffffU); // No face detection pool.
            break;
        case Command::GetMode:
        case Command::GetCurrentMode: {
            if (channel >= channels || length < 0x50)
                return bad_argument;
            const auto index = opcode == Command::GetMode
                                   ? word(packet, 12)
                                   : client.mode[channel];
            const auto modes = sensors[channel].modes;
            if (index >= modes.size())
                return bad_argument;
            std::fill(packet.begin() + 16, packet.end(), std::byte { });
            put(packet, 12, index);
            const auto dimensions =
                modes[index].width |
                (std::uint32_t { modes[index].height } << 16);
            // The capture plug-in computes VideoScaleFactor from the active
            // readout size, independently of the physical sensor crop.
            put(packet, 0x10, dimensions);
            put(packet, 0x14, dimensions);
            put(packet, 0x18, channel == 0 && modes[index].width <= 1632);
            put(packet, 0x1c, (15U << 24) | default_rate);
            put(packet, 0x20, image_pool);
            // The host supplies processed YUV only. Both Bayer pool slots
            // must be explicitly disabled or zero is treated as a pool ID.
            put(packet, 0x3c, 0xffffffffU);
            put(packet, 0x48, 0xffffffffU);
            put(packet, 0x4c, 0xffffffffU); // No alternate low-light mode.
            break;
        }
        case Command::SetMode: {
            if (length < 16 || channel >= channels)
                return bad_argument;
            const auto mode = word(packet, 12);
            if (mode >= sensors[channel].modes.size())
                return bad_argument;
            client.mode[channel] = mode;
            break;
        }
        case Command::SetMaxFrameRate:
        case Command::SetMinFrameRate: {
            if (scalars[1] < 16 || channel >= channels)
                return bad_argument;
            const auto rate = word(packet, 12) & 0xffffU;
            // The virtual sensor runs at the negotiated upper limit. The
            // lower bound is for automatic exposure in low light.
            if (opcode == Command::SetMaxFrameRate)
                client.max_rate[channel] = rate ? rate : default_rate;
            break;
        }
        case Command::CaptureStill: {
            if (channel >= channels || length < 32 || !client.running ||
                channel != client.channel)
                return bad_argument;
            if (client.pending_stills >= queue_limit)
                return no_memory;
            ++client.pending_stills;
            state.note_kernel_event_transition();
            const auto size = sensors[channel].modes[client.mode[channel]];
            if (state.camera_input) {
                // Use an exposure captured after the shutter request, even
                // when an older preview frame remains in the host mailbox.
                client.last_frame =
                    state.camera_input->published_frames(client.facing());
                state.camera_input->request_still(
                    client.facing(), size.width, size.height);
            }
            break;
        }
        case Command::SetSearchPositions: {
            if (scalars[1] < 16 || channel >= channels)
                return bad_argument;
            const auto count = word(packet, 12);
            if (!count || count > scalars[1] - 16)
                return bad_argument;
            client.search = { std::to_integer<std::uint8_t>(packet[16]),
                std::to_integer<std::uint8_t>(packet[16 + count / 2]) };
            break;
        }
        case Command::AutoFocus:
            if (length < 12 || channel >= channels)
                return bad_argument;
            // An unsolicited completion at stream start can consume a later
            // focus request. Only report a scan in response to AutoFocus.
            if (client.searches.size() >= queue_limit)
                return no_memory;
            client.searches.push_back(client.search);
            break;
        case Command::SetFocus:
        case Command::GetFocus:
        case Command::GetGainCap:
        case Command::GetMaxIntegrationTime:
        case Command::GetMinIntegrationTime:
        case Command::GetColorTemperature:
            if (length < 16 || channel >= channels)
                return bad_argument;
            if (opcode == Command::SetFocus)
                client.focus = word(packet, 12) & 255U;
            else if (opcode == Command::GetFocus)
                put(packet, 12, client.focus);
            else if (opcode == Command::GetGainCap)
                put(packet, 12, 8U << 8);
            else if (opcode == Command::GetMaxIntegrationTime)
                put(packet, 12, 33333);
            else if (opcode == Command::GetMinIntegrationTime)
                put(packet, 12, 100);
            else
                put(packet, 12, 5000);
            break;
        case Command::Start:
            if (length < 12 || channel >= channels || !client.powered)
                return bad_argument;
            client.start(state, channel);
            break;
        case Command::Stop:
        case Command::Flush:
            if (channel == client.channel)
                abort_isp_locked(state, connection);
            break;
        default: {
            // Host camera frames arrive with sensor tuning, metering and
            // noise reduction already applied. Accept the corresponding
            // firmware controls without touching the processed pixels.
            constexpr std::uint16_t host_controls[] {
                0x10e, 0x10f, 0x11b, 0x801, 0xb01, // Output and transport
                0x200, 0x201, 0x204, 0x206, 0x20c, 0x20e, 0x20f, 0x218, 0x21a,
                0x21f, 0x220, 0x224, 0x225, 0x226, 0x227, 0x229, 0x22b, 0x22e,
                0x230, 0x232, // Exposure and gain
                0x300, 0x301, 0x305, 0x308, 0x30e, 0x30f, 0x310, 0x311, 0x403,
                0x40c, 0x700, // White balance and lens tuning
                0xa01, 0xa07, 0xa09, 0xa0b, 0xa0d, 0xa0f, 0xa11, 0xa12, 0xa13,
                0xa14, 0xa15, 0xa16, 0xa17, 0xa24, 0xa25, 0xc00, 0xc01, 0xd07,
                0x8102, 0x8103, // Color and dynamic range
                0x8200, 0x8201, 0x8206, 0x8209, 0x820b, 0x820c, 0x820e, 0x820f,
                0x8303, 0x8305, 0x830e, 0x830f, 0x8401, 0x8403, 0x8404, 0x8405,
                0x8406, // Metering windows
                0xc100, 0xc101, 0xc102, 0xc103, 0xc113, 0xc114, 0xc116, 0xc200,
                0xc201, 0xc300, 0xc301, 0xc302, 0xc304, 0xc305, 0xc306, 0xc307,
                0xc308, 0xc400, 0xc401, 0xc402 // Filtering
            };
            if (std::ranges::find(
                    host_controls, static_cast<std::uint16_t>(opcode)) ==
                std::end(host_controls))
                return unsupported;
            if (scalars[1] < 12 || channel >= channels)
                return bad_argument;
            break;
        }
        }
        put(packet, 0, 0);
        return memory.copy_in(address, packet) ? success : bad_argument;
    }
}

MethodResult isp_method_locked(KernelSharedState& state, AddressSpace& memory,
    std::uint32_t connection, std::uint32_t selector,
    std::span<const std::uint64_t> scalars, std::span<const std::byte> input,
    std::uint32_t scalar_capacity, std::uint32_t output_capacity,
    Output* output)
{
    auto& client = client_locked(state, connection);
    constexpr auto invalid = iokit_abi::bad_argument;
    if (!input.empty())
        return { invalid, { } };
    switch (selector) {
    case 0: // Open
        if (scalars.size() != 1)
            return { invalid, { } };
        break;
    case 1: // Close
    case 6: // Abort captures
        if (!scalars.empty())
            return { invalid, { } };
        abort_isp_locked(state, connection);
        break;
    case 4: // IsPowered
        if (!scalar_capacity)
            return { invalid, { } };
        return { success, { client.powered ? 1U : 0U } };
    case 7: // Reset parameters
        if (!scalars.empty())
            return { invalid, { } };
        client.mode = { 2, 0 };
        client.max_rate.fill(default_rate);
        break;
    case 11:
        return { send_command(
                     state, memory, connection, client, scalars, output),
            { } };
    case 12: // Power up
    case 13: // Power down
        if (scalars.size() != 1 || scalars[0] > 1)
            return { invalid, { } };
        if (scalars[0] == 0)
            client.awaiting_rear_calibration = selector == 12;
        if (selector == 12)
            client.powered = true;
        else if (scalars[0] == client.channel) {
            abort_isp_locked(state, connection);
            client.powered = false;
        }
        break;
    case 14: { // Clock correlation
        if (output_capacity < 12)
            return { invalid, { } };
        const auto now = state.clock.now();
        std::vector<std::byte> reply(12);
        put(reply, 0, static_cast<std::uint32_t>(now));
        put(reply, 4, static_cast<std::uint32_t>(now >> 32));
        put(reply, 8, ticks(now));
        return { success, { }, std::move(reply) };
    }
    case 15: // Optional factory calibration
    case 16: { // Device status
        const auto size = selector == 15 ? 0x598U : 8U;
        if (output_capacity < size)
            return { invalid, { } };
        // Boot-time enumeration powers both lenses but skips calibration.
        // Prepare once on the first calibration read, never speculatively
        // opening a front camera (which may be motorized).
        if (selector == 15 && client.awaiting_rear_calibration) {
            client.awaiting_rear_calibration = false;
            if (!client.running && state.camera_input)
                state.camera_input->prepare_stream(
                    CameraFacing::Back, photo_stream);
        }
        return { success, { }, std::vector<std::byte>(size) };
    }
    case 23: // EnableSensorPower
        if (scalars.size() != 2 || scalars[0] > 1 || scalars[1] > 1)
            return { invalid, { } };
        if (!scalars[1] && scalars[0] == client.channel)
            abort_isp_locked(state, connection);
        break;
    case 31: // SelectBestMIPIFrequencyIndex
        if (scalars.size() != 1 || scalars[0] > 1 || !scalar_capacity)
            return { invalid, { } };
        return { success, { 0 } };
    default:
        return { unsupported, { } };
    }
    return { success, { } };
}

std::optional<MethodResult> dispatch_async_method(KernelSharedState& state,
    const ProcessContext& process, AddressSpace&, SurfaceStore* surfaces,
    std::uint32_t connection, std::uint32_t selector, std::uint32_t wake_port,
    std::span<const std::uint64_t> references,
    std::span<const std::uint64_t> scalars, std::span<const std::byte> input,
    std::uint32_t scalar_capacity, std::uint32_t output_capacity, Output*)
{
    constexpr std::size_t entry_size = 36;
    const MethodResult invalid { bad_argument, { } };
    if (selector != 5)
        return std::nullopt;
    if (!surfaces || !wake_port || references.size() != 8 || !scalars.empty() ||
        scalar_capacity || output_capacity || input.empty() ||
        input.size() % entry_size || input.size() / entry_size > queue_limit)
        return invalid;
    std::lock_guard lock { state.mach_mutex };
    const auto owner = state.iokit_connections.find(connection);
    if (owner == state.iokit_connections.end() ||
        owner->second.owner_pid != process.pid)
        return invalid;
    const auto service = state.iokit_services.find(owner->second.service_port);
    if (service == state.iokit_services.end() ||
        service->second.class_name != h4_service_class)
        return std::nullopt;
    auto& client = client_locked(state, connection);
    if (client.images.size() + client.metadata.size() +
            input.size() / entry_size >
        queue_limit)
        return MethodResult { no_memory, { } };
    // Validate the entire batch before accepting any buffer. First submissions
    // may contain a single pool. Recycled buffers may arrive interleaved.
    for (auto entries = input; !entries.empty();
        entries = entries.subspan(entry_size)) {
        const auto pool = word(entries, 32);
        if (!word(entries, 0) || word(entries, 4) || word(entries, 12) ||
            !word(entries, 16) || (pool != image_pool && pool != metadata_pool))
            return invalid;
    }
    client.paired = true;
    for (; !input.empty(); input = input.subspan(entry_size)) {
        Buffer buffer { word(input, 16) };
        std::copy(references.begin(), references.end(), buffer.refs.begin());
        buffer.refs[0] = wake_port;
        buffer.refs[1] = word(input, 0);
        buffer.refs[2] = word(input, 8);
        auto& pool =
            word(input, 32) == image_pool ? client.images : client.metadata;
        // A buffer returned by the guest is no longer outstanding even
        // when it was dropped or went straight to the movie encoder.
        if (word(input, 32) == image_pool)
            std::erase(client.delivered, buffer.surface);
        pool.push_back(buffer);
    }
    state.note_kernel_event_transition();
    return MethodResult { success, { } };
}

std::optional<std::uint64_t> next_isp_deadline_locked(
    const KernelSharedState& state)
{
    std::optional<std::uint64_t> result;
    for (const auto& [id, connection] :
        state.iokit_camera_accelerator_connections) {
        const auto& isp = connection.isp;
        if (isp && isp->ready() && (!result || isp->deadline() < *result))
            result = isp->deadline();
    }
    return result;
}

namespace {
    // Generate a small sensor pattern when there is no host camera. Reuse
    // the normal scaler even for full-resolution stills.
    CameraFrameView pattern(std::uint32_t sequence)
    {
        CameraFrameView frame;
        frame.width = 320;
        frame.height = 240;
        const auto size = frame.width * frame.height;
        frame.bytes.resize(size + size / 2);
        constexpr std::uint8_t bars[][3] { { 235, 128, 128 }, { 210, 16, 146 },
            { 170, 166, 16 }, { 145, 54, 34 }, { 106, 202, 222 },
            { 81, 90, 240 }, { 41, 240, 110 }, { 16, 128, 128 } };
        for (unsigned i = 0; i < size; ++i) {
            const auto x = i % frame.width;
            const auto& color = bars[x / 40];
            frame.bytes[i] = x == sequence % frame.width ? 235 : color[0];
            if (i < size / 2)
                frame.bytes[size + i] = color[1 + (i & 1)];
        }
        return frame;
    }

    bool write_frame(const Capture& capture, const CameraFrameSnapshot& frame,
        bool simulated, unsigned orientation, AddressSpace& memory,
        SurfaceStore& surfaces)
    {
        if (capture.metadata) {
            const auto surface = surfaces.find(capture.metadata);
            if (!surface ||
                !write_h4_metadata(memory, *surface, ticks(capture.time),
                    capture.sequence, capture.sensor_id, capture.mode,
                    capture.dimensions.width, capture.dimensions.height,
                    capture.focus, capture.scanning, capture.still,
                    capture.rate))
                return false;
        }
        if (!frame)
            return simulated &&
                   surfaces.write_camera_frame(memory, capture.image.surface,
                       pattern(capture.sequence), 0);
        const auto rotation =
            (frame->sensor_orientation_degrees + 360U - orientation) % 360U;
        return surfaces.write_camera_frame(
            memory, capture.image.surface, *frame, rotation);
    }
}

void service_due_isp_frames(KernelSharedState& state, std::uint32_t pid,
    AddressSpace& memory, SurfaceStore& surfaces, std::uint64_t now)
{
    std::unique_lock lock { state.mach_mutex };
    for (;;) {
        auto it = std::find_if(
            state.iokit_camera_accelerator_connections.begin(),
            state.iokit_camera_accelerator_connections.end(),
            [&](const auto& entry) {
                const auto& client = entry.second.isp;
                if (!client || !client->ready() || client->deadline() > now)
                    return false;
                const auto owner = state.iokit_connections.find(entry.first);
                return owner != state.iokit_connections.end() &&
                       owner->second.owner_pid == pid;
            });
        if (it == state.iokit_camera_accelerator_connections.end())
            return;
        const auto connection = it->first;
        const auto client = it->second.isp;
        const auto facing = client->facing();
        const auto input = state.camera_input;
        const std::weak_ptr<CameraStreamLease> stream = client->stream;
        const bool simulated = !input || !input->device(facing).available;
        auto frame = simulated ? nullptr : input->acquire_latest(facing);
        if (!frame && !simulated && now < client->warmup_until &&
            !input->stream_failed(facing)) {
            client->retry = now + frame_period / 4;
            state.note_kernel_event_transition();
            continue;
        }
        if (frame && frame->sequence == client->last_frame) {
            // Poll at a fraction of a frame interval while the host still
            // exposes the previous image. Do not run the guest pipeline
            // twice for the same exposure.
            client->retry = now + frame_period / 8;
            state.note_kernel_event_transition();
            continue;
        }
        client->retry = now + frame_period;
        Capture capture { client->images.front(), 0, ++client->sequence, now };
        const auto generation = client->generation;
        client->images.pop_front();
        if (client->paired) {
            capture.metadata = client->metadata.front().surface;
            client->metadata.pop_front();
            const auto& sensor =
                camera_sensors(state.camera_profile)[client->channel];
            capture.sensor_id = sensor.id;
            capture.mode = client->mode[client->channel];
            capture.dimensions = sensor.modes[capture.mode];
            capture.rate =
                std::min(client->max_rate[client->channel], default_rate);
            capture.focus = client->focus;
            if (!client->searches.empty()) {
                const auto& scan = client->searches.front();
                capture.scanning = scan.step < 2;
                capture.focus = scan.step ? scan.target : scan.first;
            }
        }
        capture.still = client->pending_stills != 0;
        state.note_kernel_event_transition();
        const auto orientation =
            facing == CameraFacing::Back
                ? state.camera_profile.back_sensor_orientation_degrees
                : state.camera_profile.front_sensor_orientation_degrees;
        lock.unlock();
        const auto written = write_frame(
            capture, frame, simulated, orientation, memory, surfaces);
        std::optional<std::uint64_t> publication;
        if (written) {
            if (!capture.metadata &&
                state.camera_profile.isp_generation ==
                    CameraIspGeneration::H3 &&
                state.darwin_version == DarwinGeneration::Ios6) {
                if (const auto backing = surfaces.find(capture.image.surface))
                    publication = backing->provenance.publication_sequence;
            }
            std::optional<CameraPreview> preview;
            if (frame && !capture.still &&
                frame->sensor_orientation_degrees == orientation) {
                if (const auto b = surfaces.find(capture.image.surface)) {
                    preview = CameraPreview { input, stream, facing, 0, false,
                        b->width, b->height };
                    preview->timestamp_ns = frame->timestamp_ns;
                }
            }
            surfaces.set_camera_preview(capture.image.surface, preview);
        }
        lock.lock();
        const auto current =
            state.iokit_camera_accelerator_connections.find(connection);
        if (current != state.iokit_camera_accelerator_connections.end() &&
            current->second.isp == client) {
            const auto active =
                client->running && client->generation == generation;
            if (active) {
                const auto end = state.clock.now();
                // Keep the sensor clock phase across scheduler jitter and
                // host-image retries. Skip missed slots without a burst.
                const std::uint64_t period =
                    (1'000'000'000ULL << 8) / capture.rate;
                const auto elapsed = now - client->next;
                client->next += (elapsed / period + 1) * period;
                client->retry = end + frame_period / 8;
                if (auto& h3 = current->second.h3; h3 && publication) {
                    auto& frames = h3->frames;
                    std::erase_if(frames, [&](const auto& entry) {
                        return entry.surface == capture.image.surface;
                    });
                    if (frames.size() >= queue_limit)
                        frames.pop_front();
                    frames.push_back(
                        { capture.image.surface, *publication, capture.time,
                            H3Client::sensor_id(facing == CameraFacing::Front),
                            h3->focus_frames != 0, capture.still, h3->focus });
                    if (h3->focus_frames) {
                        --h3->focus_frames;
                        h3->focus = h3->target;
                    }
                }
                if (written) {
                    if (frame)
                        client->last_frame = frame->sequence;
                    auto& frames = client->delivered;
                    if (frames.size() == queue_limit)
                        frames.pop_front();
                    frames.push_back(capture.image.surface);
                    client->preview_deadline = end + frame_period * 6;
                }
                if (written && !client->searches.empty() &&
                    (capture.scanning || client->searches.front().step == 2)) {
                    // A settled frame between scans gives every request
                    // its own completion, even if commands overlap.
                    client->focus = capture.focus;
                    if (++client->searches.front().step == 3)
                        client->searches.pop_front();
                }
                if (written && capture.still)
                    --client->pending_stills;
            }
            complete(state, capture,
                !active   ? aborted
                : written ? success
                          : bad_argument);
        }
    }
}

} // namespace ilemu::kernel_iokit::camera
