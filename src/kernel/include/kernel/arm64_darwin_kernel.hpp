// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "filesystem/hfs_volume_layout.hpp"
#include "foundation/device_model.hpp"
#include "kernel/arm64_shared_region.hpp"
#include "mach/mach_namespace.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>

namespace ilemu {

class AddressSpace64;
class Cpu64;
class Output;
struct KernelSharedState;
struct ProcessContext;

class Arm64DarwinKernel {
public:
    Arm64DarwinKernel(
        AddressSpace64& memory, Output& output, std::filesystem::path rootfs);
    Arm64DarwinKernel(AddressSpace64& memory, Output& output,
        std::filesystem::path rootfs, const DeviceModel& device);
    Arm64DarwinKernel(AddressSpace64& memory, Output& output,
        std::filesystem::path rootfs,
        std::shared_ptr<KernelSharedState> shared_state, ProcessContext process,
        const DeviceModel& device);
    ~Arm64DarwinKernel();
    Arm64DarwinKernel(const Arm64DarwinKernel&) = delete;
    Arm64DarwinKernel& operator=(const Arm64DarwinKernel&) = delete;

    void dispatch(Cpu64& cpu, std::uint32_t svc_immediate);
    [[nodiscard]] bool exited() const;
    [[nodiscard]] int exit_status() const;

private:
    using Arguments = std::array<std::uint64_t, 8>;

    struct ReturnValue {
        std::uint64_t first { };
        std::uint64_t second { };
        std::uint32_t error { };

        static ReturnValue failure(std::uint32_t error)
        {
            return { 0, 0, error };
        }
    };

    struct OpenFile {
        int descriptor;
        std::filesystem::path path;
        std::string guest_path;
        std::uint32_t status_flags;
        bool close_on_exec;
    };

    ReturnValue dispatch_bsd(std::uint32_t number, const Arguments& args);
    std::uint64_t dispatch_mach(
        Cpu64& cpu, std::uint32_t trap, const Arguments& args);
    void dispatch_platform(Cpu64& cpu);

    [[nodiscard]] std::filesystem::path resolve_guest_path(
        std::string_view path, bool follow_final_symlink = true) const;
    [[nodiscard]] int available_descriptor(int minimum = 0) const;
    ReturnValue open(const Arguments& args);
    ReturnValue close(int fd);
    ReturnValue read(int fd, std::uint64_t address, std::uint64_t length,
        std::uint64_t offset, bool positioned);
    ReturnValue write(int fd, std::uint64_t address, std::uint64_t length);
    ReturnValue stat(std::uint32_t number, const Arguments& args);
    ReturnValue getattrlist(const Arguments& args);
    ReturnValue getdirentries64(const Arguments& args);
    ReturnValue statfs(std::uint32_t number, const Arguments& args);
    ReturnValue fcntl(const Arguments& args);
    ReturnValue mmap(const Arguments& args);
    ReturnValue sysctl(const Arguments& args);
    std::uint32_t mach_vm_allocate(const Arguments& args, bool map);
    std::uint32_t mach_port_allocate(const Arguments& args);
    std::uint32_t mach_self_port(std::uint32_t object);
    void trace_unknown(std::int32_t number);

    AddressSpace64& memory_;
    Output& output_;
    std::filesystem::path rootfs_;
    DeviceModel device_;
    hfs::VolumeLayout hfs_volumes_;
    hfs::MetadataProvider hfs_metadata_;
    std::filesystem::path working_directory_ = "/";
    Arm64SharedRegion shared_region_;
    std::shared_ptr<KernelSharedState> shared_state_;
    std::unique_ptr<ProcessContext> process_;
    xnu::ipc::MachNamespaceTable& namespace_;
    std::map<int, OpenFile> files_;
    std::set<std::int32_t> unknown_calls_;
};

} // namespace ilemu
