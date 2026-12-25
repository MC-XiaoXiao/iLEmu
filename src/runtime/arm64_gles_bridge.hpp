// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "arm64_host_gles.hpp"

#include <array>
#include <chrono>
#include <map>
#include <memory>

namespace ilemu {
class AddressSpace64;
class Cpu64;
class Arm64DisplayResources;
class Output;
struct Arm64State;
struct KernelSharedState;

namespace runtime_detail {
    // Selectively route a verified context-first GLI dispatch table to the
    // host. Native entries remain callable for everything outside the supported
    // path.
    class Arm64GlesBridge {
    public:
        using Functions = EaglContextFirstArm64Profile::Functions;
        [[nodiscard]] static std::optional<Functions> resolve(
            const DyldSharedCache&, bool use_host_contexts = false);
        void install(AddressSpace64&, const Functions&, std::uint32_t slide,
            bool use_host_contexts = false, Output* output = nullptr, Cpu64* cpu = nullptr);
        void flush_shared_publications() const;
        void forget_thread(std::uint32_t slot);
        // A vfork child borrows the parent's map and must not free its gateway.
        void inherit_call(std::uint32_t caller, Cpu64* cpu, AddressSpace64* private_memory);
        void reset(Cpu64&);
        [[nodiscard]] bool waiting_for_host(std::uint32_t thread) const;
        [[nodiscard]] std::chrono::steady_clock::time_point host_wait_deadline() const;
        [[nodiscard]] bool has_pending_host_call() const;
        [[nodiscard]] bool host_call_may_progress() const;
        [[nodiscard]] bool has_pipelined_work() const;
        [[nodiscard]] std::vector<std::uint32_t> complete_host_calls();
        [[nodiscard]] bool dispatch(AddressSpace64&, Arm64State&,
            std::uint32_t svc, std::uint32_t pid, std::uint32_t thread,
            Arm64DisplayResources&, bool gpu_denied = false,
            KernelSharedState* = nullptr);
        [[nodiscard]] Arm64HostGles::SliceLocalResult dispatch_slice_local(AddressSpace64&, Arm64State&,
            std::uint32_t svc, std::uint32_t thread, Arm64DisplayResources&, bool gpu_denied,
            bool* check_time_next = nullptr);

    private:
        friend struct Arm64HostGlesSamplingCheck;
        enum class Gl : std::size_t {
            Clear,
            ClearColor,
            BindFramebuffer,
            BindRenderbuffer,
            FramebufferRenderbuffer,
            FramebufferTexture,
            CheckFramebufferStatus,
            RenderbufferStorage,
            RenderbufferStorageMultisample,
            DeleteFramebuffers,
            DeleteRenderbuffers,
            Enable,
            Disable,
            ColorMask,
            Count
        };
        enum class Native : std::size_t { Create, SetInteger, Destroy, Count };
        static constexpr auto gl_count = static_cast<std::size_t>(Gl::Count);
        static constexpr auto native_count =
            static_cast<std::size_t>(Native::Count);

        struct Context {
            std::array<std::uint64_t, gl_count> original { };
            std::uint64_t table { };
            std::map<std::uint32_t, std::uint32_t> attachments;
            std::map<std::uint32_t, std::uint32_t> renderbuffers;
            std::uint32_t framebuffer { };
            std::uint32_t renderbuffer { };
            std::uint32_t color { };
            bool complete { };
            bool scissor { };
            bool color_mask { true };
        };
        struct Continuation {
            enum class Kind { Create, Attach, FramebufferStatus } kind;
            std::uint64_t return_address;
            std::uint64_t context;
            std::uint64_t table;
            std::uint32_t surface;
        };
        void invoke(AddressSpace64&, Arm64State&, std::uint32_t pid,
            std::uint32_t thread, Arm64DisplayResources&, Native);
        void finish(AddressSpace64&, Arm64State&, std::uint32_t thread);
        void install_context(
            AddressSpace64&, std::uint64_t address, std::uint64_t table);
        void issue(AddressSpace64&, Arm64State&, std::uint32_t pid,
            std::uint32_t thread, Arm64DisplayResources&, Gl);

        std::array<std::uint64_t, native_count> native_entries_ { };
        std::array<std::uint32_t, gl_count> slots_ { };
        std::map<std::uint64_t, Context> contexts_;
        std::map<std::uint32_t, std::vector<Continuation>> calls_;
        std::shared_ptr<Arm64HostGles> host_;
        std::uint64_t gateway_ { };
    };

} // namespace runtime_detail
} // namespace ilemu
