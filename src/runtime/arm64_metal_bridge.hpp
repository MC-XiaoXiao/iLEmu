// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cstdint>
#include <memory>
#include <optional>

namespace ilemu {
class AddressSpace64;
class Arm64DisplayResources;
struct Arm64State;
class DyldSharedCache;
class GlesRenderer;
class UserlandHleRegistry64;

class Arm64MetalBridge {
public:
    static constexpr uint32_t gateway_svc = 0xa9;
    struct Functions {
        uint64_t create_device { }, copy_devices { }, get_class { },
            get_protocol { }, allocate_class { }, add_protocol { },
            add_method { }, register_class { }, register_name { },
            create_instance { }, send { }, send_super { }, retain { },
            release { }, object_class { }, method_description { },
            surface_id { }, data_size { }, data_map { };
        uint64_t private_renderer_start {}, private_renderer_size {};
    };
    static std::optional<Functions> resolve(const DyldSharedCache&);
    Arm64MetalBridge();
    ~Arm64MetalBridge();
    bool install(UserlandHleRegistry64&, AddressSpace64&, Functions,
        uint64_t slide, std::shared_ptr<GlesRenderer> renderer = { });
    bool dispatch(Arm64State&, uint32_t thread, uint32_t pid,
        Arm64DisplayResources&, bool gpu_denied);
    void inherit(const Arm64MetalBridge&, AddressSpace64&);
    void forget_thread(uint32_t);
    void reset();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
