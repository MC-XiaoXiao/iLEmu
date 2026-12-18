// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "h3.hpp"
#include "isp.hpp"
#include "wire.hpp"

#include "kernel/iokit_abi.hpp"
#include "kernel/kernel_shared_state.hpp"

#include <algorithm>
#include <limits>

namespace ilemu::kernel_iokit::camera {
namespace {
    using namespace iokit_abi;

    constexpr auto not_open = 0xe00002cdU;
    constexpr auto not_powered = 0xe00002e3U;
    constexpr auto exclusive_access = 0xe00002c5U;

    // H2ISP has two extra CPU register methods and an AE divider method.
    // The remaining operations through Apply3AWindowSettings have the same
    // order in H3ISP, which also accepts a sensor argument for controls.
    enum Selector : std::uint32_t {
        Open = 0,
        Close = 1,
        ReadData = 2,
        WriteData = 3,
        ReadRegister = 4,
        WriteRegister = 5,
        PowerUp = 6,
        PowerDown = 7,
        IsPowered = 8,
        Capture = 9,
        Abort = 10,
        Autofocus = 11,
        ReadSensor = 12,
        WriteSensor = 13,
        GetExposureWindow = 14,
        SetFocusBracketing = 29,
        Reset = 30,
        ManualExposure = 31,
        Sharpen = 32,
        ColorCurves = 33,
        NoiseReduction = 34,
        GetModule = 40,
        FocusEarlyOut = 43,
        SetColor = 44,
        GetColor = 45,
        SetExposureSpeed = 47,
        ApplyWindows = 51,
        SensorInterface = 55,
        EnableExposure = 68,
        Torch = 69,
        GetRedEye = 70,
        SetRedEye = 71,
        MaxFrameRate = 72,
        ThermalLimit = 73,
        GetTorch = 74,
        EdgeColor = 75,
        GetColorTemperature = 76,
        SetColorTemperature = 77,
        Histogram = 78,
        DynamicMetering = 80,
        ColorWarmup = 81,
        ScalerSharpen = 82,
        GetStatus = 83,
        ReadCpu = 0x100,
        WriteCpu,
        SetExposureDivider
    };

    std::uint32_t h2_selector(std::uint32_t selector)
    {
        if (selector < 6)
            return selector;
        if (selector < 8)
            return selector == 6 ? ReadCpu : WriteCpu;
        if (selector < 26)
            return selector - 2;
        return selector == 26 ? SetExposureDivider : selector - 3;
    }

    MethodResult module_params(
        const H3Client& client, const CameraHardwareProfile& profile, bool h2)
    {
        MethodResult result { success, { } };
        auto& bytes = result.inband_output;
        if (h2) {
            // H2ISPModuleParamsStruct consists of three 16-bit fields.
            bytes.resize(6);
            put(bytes, 0, 0x035d);
            return result;
        }
        // H3ISPModuleParamsStruct has two sensor descriptors followed by
        // the shared pixel format, enabled sensors and active sensor.
        bytes.resize(0x38);
        for (std::size_t i = 0; i < client.sensors.size(); ++i) {
            if (!(i ? profile.front_present : profile.back_present))
                continue;
            const auto base = i * 0x14;
            const auto id = H3Client::sensor_id(i != 0);
            put(bytes, base, (id << 16U) | 1U);
            put(bytes, base + 12, client.sensors[i].frame_size);
            put(bytes, base + 16, client.sensors[i].frame_rate);
        }
        put(bytes, 0x28, client.frame_format);
        put(bytes, 0x2c, client.sensor_type);
        put(bytes, 0x30, client.active_sensor);
        return result;
    }

    MethodResult transfer_parameter(H3Client& client, bool h2,
        std::uint32_t selector, std::span<const std::uint64_t> scalars,
        std::span<const std::byte> input, std::uint32_t output_capacity)
    {
        // Ordered get/set pairs for AE window, AE weights, AWB window,
        // AF window, focus parameters and AE/AWB/AF bracketing.
        const auto index = (selector - GetExposureWindow) / 2U;
        const std::array sizes { 10U, 32U, 8U, 46U, 18U, h2 ? 40U : 44U, 24U,
            16U };
        const bool per_sensor = index < 4 && !h2;
        const unsigned count = unsigned(per_sensor) + unsigned(index == 1);
        if (scalars.size() != count || (per_sensor && scalars.back() > 1))
            return { bad_argument, { } };
        auto& sensor = client.sensors[per_sensor ? scalars.back() : 0];
        auto& value = sensor.parameters[index];
        if (selector % 2) {
            if (input.size() != sizes[index] || output_capacity)
                return { bad_argument, { } };
            value.assign(input.begin(), input.end());
            return { success, { } };
        }
        if (!input.empty() || output_capacity < sizes[index])
            return { bad_argument, { } };
        value.resize(sizes[index]);
        return { success, { }, value };
    }

    MethodResult access_register(H3Client& client, bool h2,
        std::uint32_t selector, std::span<const std::uint64_t> scalars,
        std::uint32_t scalar_capacity)
    {
        const bool write = selector % 2 != 0;
        const auto bank = selector & ~1U;
        const bool sensor = bank == ReadSensor && !h2;
        const auto count =
            1U + unsigned(write) + unsigned(sensor || bank == ReadData);
        if (scalars.size() != count ||
            (write ? scalar_capacity != 0 : scalar_capacity < 1))
            return { bad_argument, { } };
        const auto subkey = sensor             ? scalars.back()
                            : bank == ReadData ? scalars[1]
                                               : 0;
        const std::array key { bank, static_cast<std::uint32_t>(scalars[0]),
            static_cast<std::uint32_t>(subkey) };
        auto& registers = client.registers;
        const auto it = registers.find(key);
        if (!write)
            return { success, { it == registers.end() ? 0U : it->second } };
        // Never allow guest-supplied register addresses to grow state without
        // bound.
        if (it == registers.end() && registers.size() >= 256)
            return { no_memory, { } };
        registers[key] =
            static_cast<std::uint32_t>(scalars[sensor ? 1 : count - 1]);
        return { success, { } };
    }
} // namespace

std::vector<std::byte> h3_metadata(KernelSharedState& state, std::uint32_t pid,
    std::uint32_t surface, std::uint64_t publication, bool remove)
{
    std::lock_guard lock { state.mach_mutex };
    for (const auto& [id, connection] :
        state.iokit_camera_accelerator_connections) {
        if (!connection.h3)
            continue;
        const auto owner = state.iokit_connections.find(id);
        if (owner == state.iokit_connections.end() ||
            owner->second.owner_pid != pid)
            continue;
        auto& frames = connection.h3->frames;
        const auto frame = std::ranges::find_if(frames, [&](const auto& entry) {
            return entry.surface == surface && entry.publication == publication;
        });
        if (frame == frames.end())
            continue;
        if (remove) {
            frames.erase(frame);
            return { };
        }
        // H3ISPFrameMetaDataStruct. The receiver computes EXIF exposure and
        // brightness from the integration ticks, clock and Q8 gain values.
        std::vector<std::byte> data(0x1230);
        constexpr auto unity = 256U;
        put(data, 0x70, 400'000); // 1/60 s at 24 MHz.
        put(data, 0x74, unity | unity << 16); // Analog and digital gains.
        put(data, 0x78, unity | 128U << 16); // Sensor gain and mean luma.
        data[0x7c] = std::byte { 1 }; // AE stable
        put(data, 0x80, unity | 2400U << 16); // Gain and clock in 10 kHz.
        data[0x86] = std::byte { 1 }; // AWB stable
        for (unsigned i = 0; i < 10; ++i)
            put(data, 0x98 + i * 4, 1U << 16); // Focus and peak scores.
        // The receiver reports completion after the scanning (2) to
        // focused (1) transition, preserving its pending AF notification.
        data[0xc0] = frame->scanning ? std::byte { 2 } : std::byte { 1 };
        data[0xc1] = std::byte { frame->focus };
        data[0xc2] = std::byte { 1 }; // Host lens is settled at each sample.
        if (frame->still)
            data[0xc5] = std::byte { 1 };
        // The two words are high first, like the asynchronous callback.
        put(data, 0xcc, static_cast<std::uint32_t>(frame->time >> 32));
        put(data, 0xd0, static_cast<std::uint32_t>(frame->time));
        std::fill_n(data.begin() + 0x140, 64, std::byte { 128 });
        put(data, 0x1ac, frame->sensor_id);
        return data;
    }
    return { };
}

MethodResult h3_method_locked(KernelSharedState& state, AddressSpace&,
    std::uint32_t connection, std::uint32_t selector,
    std::span<const std::uint64_t> scalars, std::span<const std::byte> input,
    std::uint32_t scalar_capacity, std::uint32_t output_capacity, Output*)
{
    const auto& profile = state.camera_profile;
    const bool h2 = profile.isp_generation == CameraIspGeneration::H2;
    if (selector > (h2 ? 54U : 84U))
        return { unsupported, { } };
    if (h2)
        selector = h2_selector(selector);

    const auto valid = [&](std::size_t count, std::size_t bytes = 0) {
        return scalars.size() == count && input.size() == bytes &&
               !scalar_capacity && !output_capacity;
    };
    const auto ack = [&](std::size_t count,
                         std::size_t bytes = 0) -> MethodResult {
        return { valid(count, bytes) ? success : bad_argument, { } };
    };
    auto& ptr = state.iokit_camera_accelerator_connections[connection].h3;
    if (selector == Open) {
        if (!valid(1))
            return { bad_argument, { } };
        if (ptr)
            return { exclusive_access, { } };
        ptr = std::make_shared<H3Client>();
        return { success, { } };
    }
    if (!ptr)
        return { not_open, { } };
    auto& client = *ptr;
    if (selector >= GetExposureWindow && selector <= SetFocusBracketing) {
        if (scalar_capacity)
            return { bad_argument, { } };
        return transfer_parameter(
            client, h2, selector, scalars, input, output_capacity);
    }

    switch (selector) {
    case Close:
    case Abort:
    case PowerDown:
        if (!valid(0))
            return { bad_argument, { } };
        abort_isp_locked(state, connection);
        if (selector == Close)
            ptr.reset();
        else if (selector == PowerDown)
            client.powered = false;
        return { success, { } };
    case Reset:
        if (!valid(0))
            return { bad_argument, { } };
        client.registers.clear();
        for (auto& sensor : client.sensors) {
            sensor.parameters = { };
            sensor.color_space = 0;
        }
        return { success, { } };
    case GetModule:
    case GetStatus:
        if (!scalars.empty() || !input.empty() || scalar_capacity ||
            output_capacity < (selector == GetStatus ? 28U
                                  : h2               ? 6U
                                                     : 56U))
            return { bad_argument, { } };
        if (selector == GetStatus)
            return { success, { }, std::vector<std::byte>(28) };
        return module_params(client, profile, h2);
    case IsPowered:
        if (!input.empty() || !scalars.empty() || !scalar_capacity ||
            output_capacity)
            return { bad_argument, { } };
        return { success, { client.powered ? 1U : 0U } };
    case PowerUp: {
        if (!valid(h2 ? 3 : 6) ||
            std::any_of(scalars.begin(), scalars.end(), [](auto v) {
                return v > std::numeric_limits<std::uint32_t>::max();
            }))
            return { bad_argument, { } };
        const auto type = h2 ? 0U : static_cast<std::uint32_t>(scalars[5]);
        if (type > 2 || (type != 1 && !profile.back_present) ||
            (type != 0 && !profile.front_present))
            return { bad_argument, { } };
        client.sensor_type = type;
        client.active_sensor = type == 1 ? 1U : 0U;
        client.frame_format = static_cast<std::uint32_t>(scalars[1]);
        client.sensors[0].frame_size = static_cast<std::uint32_t>(scalars[0]);
        client.sensors[0].frame_rate = static_cast<std::uint32_t>(scalars[2]);
        if (!h2) {
            client.sensors[1].frame_size =
                static_cast<std::uint32_t>(scalars[3]);
            client.sensors[1].frame_rate =
                static_cast<std::uint32_t>(scalars[4]);
        }
        client.powered = true;
        return { success, { } };
    }
    case Capture: {
        // The first two 64-bit fields carry a 32-bit function and refcon.
        // H3 appends a raw-surface ID and a sensor selector.
        if (!valid(0, h2 ? 40 : 48) || word(input, 4) || word(input, 12) ||
            !word(input, 8) || word(input, 16) == 0xffffffffU)
            return { bad_argument, { } };
        if (!client.powered)
            return { not_powered, { } };
        const auto sensor = h2 ? 0U : word(input, 44);
        if (sensor > 1 ||
            (client.sensor_type != 2 && sensor != client.sensor_type))
            return { bad_argument, { } };
        const auto result = queue_h3_frame_locked(state, connection,
            word(input, 0), word(input, 8), word(input, 16), sensor == 1);
        if (result == success)
            client.active_sensor = sensor;
        return { result, { } };
    }
    case WriteData:
        // H3ISP requests a single shutter exposure through data bank zero.
        if (!h2 && valid(3) && !scalars[0] &&
            (scalars[1] == 0x33 || scalars[1] == 0x34) && scalars[2] == 1)
            return { request_h3_still_locked(state, connection), { } };
        [[fallthrough]];
    case ReadData:
    case ReadRegister:
    case WriteRegister:
    case ReadCpu:
    case WriteCpu:
    case ReadSensor:
    case WriteSensor:
        if (!input.empty() || output_capacity)
            return { bad_argument, { } };
        return access_register(client, h2, selector, scalars, scalar_capacity);
    case SetColor:
        if (!valid(h2 ? 1 : 2) || (!h2 && scalars[1] > 1))
            return { bad_argument, { } };
        client.sensors[h2 ? 0 : scalars[1]].color_space =
            static_cast<std::uint32_t>(scalars[0]);
        return { success, { } };
    case GetColor:
        if (scalars.size() != (h2 ? 0U : 1U) || (!h2 && scalars[0] > 1) ||
            !input.empty() || !scalar_capacity || output_capacity)
            return { bad_argument, { } };
        return { success, { client.sensors[h2 ? 0 : scalars[0]].color_space } };
    // Exposure, focus and white balance are managed by the host camera.
    // Accept the legacy ISP tuning requests without driving host hardware.
    case Autofocus:
        if (!valid(0))
            return { bad_argument, { } };
        if (!h2) {
            // The scan table contains up to 17 lens positions and a count.
            // Reflect the programmed range in the completion notification.
            const auto& positions = client.sensors[0].parameters[4];
            if (positions.size() == 18) {
                const auto count = std::to_integer<unsigned>(positions.back());
                if (count && count < positions.size()) {
                    client.focus =
                        std::to_integer<std::uint8_t>(positions.front());
                    client.target =
                        std::to_integer<std::uint8_t>(positions[count / 2]);
                }
            }
            client.focus_frames = 2;
        }
        return { success, { } };
    case SensorInterface:
    case Torch:
    case ThermalLimit:
        return ack(1);
    case EnableExposure:
    case MaxFrameRate:
    case ScalerSharpen:
        return ack(2);
    case EdgeColor:
        return ack(3);
    case GetColorTemperature:
        if (scalars.size() != 1 || !input.empty() || !scalar_capacity ||
            output_capacity)
            return { bad_argument, { } };
        return { success, { 5000U } };
    case SetColorTemperature:
        return ack(4);
    case Histogram:
        return ack(0, 16);
    case DynamicMetering:
        return ack(1, 14);
    case ColorWarmup:
        return ack(1, 2);
    case GetTorch:
        if (!scalars.empty() || !input.empty() || scalar_capacity ||
            output_capacity < 16)
            return { bad_argument, { } };
        return { success, { }, std::vector<std::byte>(16) };
    case GetRedEye:
        if (!scalars.empty() || !input.empty() || scalar_capacity ||
            output_capacity < client.red_eye.size())
            return { bad_argument, { } };
        return { success, { },
            { client.red_eye.begin(), client.red_eye.end() } };
    case SetRedEye:
        if (!valid(0, client.red_eye.size()))
            return { bad_argument, { } };
        std::copy(input.begin(), input.end(), client.red_eye.begin());
        return { success, { } };
    case ApplyWindows:
        return ack(h2 ? 0 : 1);
    case ManualExposure:
        return ack(h2 ? 0 : 1, 16);
    case ColorCurves:
        return ack(h2 ? 0 : 1, 114);
    case NoiseReduction:
        return ack(h2 ? 0 : 1, 3);
    case FocusEarlyOut:
        return ack(0, 4);
    case SetExposureDivider:
        return ack(1);
    case SetExposureSpeed:
        return ack(h2 ? 1 : 3);
    default:
        if (selector == Sharpen || (selector >= 35 && selector <= 39) ||
            selector == 41 || selector == 42 ||
            (selector >= 46 && selector <= 50))
            return ack(h2 ? 1 : 2);
        return { unsupported, { } };
    }
}

} // namespace ilemu::kernel_iokit::camera
