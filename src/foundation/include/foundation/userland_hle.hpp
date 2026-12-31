// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Register and dispatch guest userland call adapters with access to
// native fallback paths.

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "execution/run.hpp"
#include "foundation/address_space.hpp"
#include "foundation/arm_cpu_model.hpp"
#include "foundation/content_identity.hpp"
#include "foundation/firmware_routine.hpp"
#include "foundation/event_delivery.hpp"
#include "foundation/host_completion.hpp"

namespace ilemu {

class Cpu;
class DyldSharedCache;
class ImmutableArtifactView;
class MachOImage;
struct MachSymbol;
class Output;

// ARM SVC immediates in this namespace are emitted only into intercepted
// userspace framework entry points. Darwin's syscall gate uses SVC 0x80.
inline constexpr std::uint32_t userland_hle_svc_namespace = 0x00fa0000U;
inline constexpr std::uint32_t userland_hle_svc_namespace_mask = 0x00ff0000U;
inline constexpr std::uint32_t userland_hle_call_mask = 0x0000ffffU;
inline constexpr std::uint32_t userland_hle_thumb_svc = 0x000000faU;

class UserlandHleRegistry;

class UserlandHleCall {
public:
    using Continuation = std::function<void(UserlandHleCall&)>;

    [[nodiscard]] std::span<const std::uint32_t> uniform_payload() const { return uniform_payload_; }
    [[nodiscard]] std::uint32_t argument(std::size_t index) const;
    [[nodiscard]] bool would_fault(std::uint32_t address, std::size_t size) const
    {
        return parallel_fast_ && memory_.needs_file_fault(address, size);
    }
    [[nodiscard]] bool arguments_would_fault(std::size_t count) const;
    // Native dispatch-table ABIs may prepend context words to a public ABI.
    // Aliases retain those words separately while reusing the same handler.
    [[nodiscard]] std::optional<std::uint32_t> prefix_argument(
        std::size_t index) const;
    [[nodiscard]] std::vector<std::string> installed_functions(
        std::string_view prefix) const;
    [[nodiscard]] std::optional<std::vector<std::byte>> original_function_code(
        std::string_view symbol, std::size_t size) const;
    [[nodiscard]] std::optional<std::uint32_t> callable_alias(
        std::string_view symbol, std::uint8_t prefix_arguments);
    // Export an exact registered handler into a host-owned dispatch table,
    // including when the firmware no longer exports the optional entry.
    [[nodiscard]] std::optional<std::uint32_t> callable_handler(
        std::string_view image_suffix, std::string_view symbol,
        std::uint8_t prefix_arguments);
    [[nodiscard]] std::optional<std::string> string_argument(
        std::size_t index, std::size_t maximum_size = 4096) const;
    [[nodiscard]] std::optional<std::string> objc_string_argument(
        std::size_t index, std::size_t maximum_size = 4096) const;
    [[nodiscard]] bool write32(std::uint32_t address, std::uint32_t value);
    [[nodiscard]] std::uint32_t intern_string(std::string_view value);
    [[nodiscard]] std::uint32_t allocate_data(
        std::size_t size, std::size_t alignment = alignof(std::max_align_t));
    [[nodiscard]] std::uint64_t symbol_generation() const;
    [[nodiscard]] std::uint64_t loaded_image_generation() const;
    [[nodiscard]] std::optional<std::uint32_t> symbol_address(
        std::string_view symbol) const;
    [[nodiscard]] bool image_loaded(std::string_view image_suffix) const;
    [[nodiscard]] bool image_loaded_beneath(std::string_view directory) const;
    void set_return(std::uint32_t value);
    // Publish a core-owned continuation. The handler must return immediately;
    // no guest return/PC update occurs until the readiness predicate succeeds.
    // Neither closure may retain this call or its temporary Cpu reference.
    void suspend_until(std::function<bool()> ready, Continuation completion,
        std::uint64_t completion_sequence = 0);
    // An implementation wait on host work retains the Guest execution turn.
    // Actual Guest waits continue to use suspend_until.
    void suspend_for_host(std::function<bool()> ready, Continuation completion,
        HostCompletionTicket ticket = { });
    // The image gate must also guarantee that the next register-only
    // handlers cannot block, redirect or access guest memory.
    void allow_register_calls() { allow_register_calls_ = true; }
    // A different bridge may resume a learned, r0-guarded table only
    // after its owner revalidates the context at this return boundary.
    void resume_register_calls(std::string_view image,
        const std::function<bool(std::uint32_t)>& eligible);
    [[nodiscard]] bool has_pending_completion() const
    {
        return static_cast<bool>(pending_completion_);
    }

    // Continue at another registered guest entry while preserving the caller's
    // link register. This supports compatibility adapters that finish through
    // the firmware's own implementation instead of duplicating it on the host.
    [[nodiscard]] bool tail_call_registered(std::string_view symbol);
    // Invoke a mapped guest function and run a host continuation after it
    // returns. The firmware function keeps its native ABI and object lifecycle;
    // the continuation only adapts the surrounding service transaction.
    [[nodiscard]] bool call_guest_function(
        std::string_view symbol, Continuation continuation);
    // Invoke a firmware-provided function pointer using the same return gate
    // as a named guest function. Bit zero selects Thumb mode.
    [[nodiscard]] bool call_guest_callback(
        std::uint32_t address, Continuation continuation);
    // Queue a mapped guest function for the consumer thread's next receive-only
    // Mach-message boundary. This models a run-loop service notification after
    // the initiating call unwinds, without a polling thread or host timer.
    [[nodiscard]] bool defer_guest_function(std::string_view symbol,
        Continuation setup, Continuation completion = { });
    // Queue the next guest step of an already-delivering deferred transaction.
    // It runs before the intercepted Mach receive is retried, so multi-function
    // service decoding remains one event-loop delivery.
    [[nodiscard]] bool continue_deferred_guest_function(std::string_view symbol,
        Continuation setup, Continuation completion = { });
    // Continue the current deferred transaction through a runtime-registered
    // guest callback. Function pointers retain the ARM/Thumb selector in bit
    // zero, just like native Darwin callback registrations.
    [[nodiscard]] bool continue_deferred_guest_callback(std::uint32_t address,
        Continuation setup, Continuation completion = { });
    // A guest frontend can combine firmware calls on the current thread.
    // Function pointers retain the ARM/Thumb selector for guest BLX.
    [[nodiscard]] std::optional<std::uint32_t> guest_function_pointer(
        std::string_view symbol) const;
    [[nodiscard]] bool setup_deferred_arm_frontend(
        std::span<const std::uint8_t> image, std::span<const std::byte> arguments,
        std::uint32_t frame_bytes);
    // Run one ARM adapter through the regular guest return gate. The
    // continuation receives the address of the in/out arguments on the
    // guest stack, with the caller's stack pointer already restored.
    [[nodiscard]] bool call_arm_frontend(std::span<const std::uint8_t> image,
        std::span<const std::byte> arguments, std::uint32_t frame_bytes,
        std::function<void(UserlandHleCall&, std::uint32_t)> completion);
    // A Thumb frontend overwrites up to six bytes beyond the SVC. Keep
    // those bytes as well as the trap for later firmware pass-through.
    struct ArmFrontendPatch {
        std::uint32_t address;
        std::uint16_t registration;
        std::uint8_t size;
        std::array<std::byte, 8> original, replacement;
    };
    // Redirect exact ARM bridge entries to a position-independent guest
    // image. Each export starts with an (entry, fallback SVC) offset pair
    // in the image directory. Returns the adjacent private data region.
    [[nodiscard]] std::optional<std::uint32_t> install_arm_frontend(
        std::span<const std::string_view> symbols,
        std::span<const std::uint8_t> image, std::span<const std::byte> initial,
        std::string_view* failed_symbol = nullptr, bool allow_sparse = false,
        std::size_t* installed_count = nullptr,
        std::vector<ArmFrontendPatch>* saved_patches = nullptr,
        std::uint32_t data_pages = 1);
    // Replay a captured frontend command through the ordinary handler without
    // replacing the trapping call's ABI. A suspended command must be resumed
    // with its own arguments before the outer call can continue.
    [[nodiscard]] UserlandHleCall frontend_command(std::string_view symbol,
        std::span<const std::uint32_t> arguments, std::uint32_t context = 0) const;
    struct HostWait {
        std::function<bool()> ready;
        Continuation resume;
        HostCompletionTicket ticket;
    };
    [[nodiscard]] HostWait take_host_wait();
    [[nodiscard]] bool restore_arm_frontend(std::span<const ArmFrontendPatch> patches);
    // Verify the firmware at the intercepted entry before installing an ARMv7
    // argument gate. Calls outside the inclusive range stay in the guest.
    [[nodiscard]] bool guard_unsigned_argument(
        std::size_t index, std::uint32_t minimum, std::uint32_t maximum,
        const FirmwareRoutine& routine);
    [[nodiscard]] std::optional<std::uint32_t> argument_guard_entry() const;
    // Resume a firmware routine that has already established its guest frame.
    // Bit zero selects Thumb mode, as with a guest branch target.
    void resume_original_at(
        std::uint32_t address, bool remove_interception = false);
    // Stop intercepting this entry in the current process and execute the
    // original guest implementation from its first instruction.
    void resume_original();
    // Execute the original implementation through a small trampoline while
    // retaining the entry interception for later calls.
    void resume_original_persistently();
    // As above, then invoke a host continuation before returning to the guest
    // caller. The continuation may tail-call another registered guest entry.
    void resume_original_persistently(Continuation continuation);

    [[nodiscard]] Cpu& cpu() const { return cpu_; }
    [[nodiscard]] AddressSpace& memory() const { return memory_; }
    [[nodiscard]] Output& output() const { return output_; }
    [[nodiscard]] std::uint32_t process_id() const { return process_id_; }
    [[nodiscard]] std::string_view symbol() const { return symbol_; }
    [[nodiscard]] std::uint32_t entry_address() const { return entry_address_; }

private:
    friend class OpenGlesDispatchHle;
    friend class UserlandHleRegistry;
    struct ArmFrame {
        std::uint32_t entry;
        std::uint32_t stack;
    };
    [[nodiscard]] std::optional<ArmFrame> prepare_arm_frame(
        std::span<const std::uint8_t> image, std::span<const std::byte> arguments,
        std::uint32_t frame_bytes);
    UserlandHleCall(UserlandHleRegistry& registry, Cpu& cpu,
        AddressSpace& memory, Output& output, std::uint32_t process_id,
        std::string_view symbol, std::uint8_t prefix_arguments = 0U);
    [[nodiscard]] std::optional<std::uint32_t> callable_entry(std::uint16_t id,
        std::string_view symbol, std::uint8_t prefix_arguments);

    UserlandHleRegistry& registry_;
    Cpu& cpu_;
    AddressSpace& memory_;
    Output& output_;
    std::uint32_t process_id_ { };
    std::string_view symbol_;
    std::array<std::uint32_t, 4> prefix_arguments_ { };
    std::uint8_t prefix_argument_count_ { };
    bool allow_register_calls_ { };
    bool resume_register_calls_ { };
    bool parallel_fast_ { false };
    bool deferred_to_serial_ { false };
    bool defer_parallel_call()
    {
        if (parallel_fast_)
            deferred_to_serial_ = true;
        return parallel_fast_;
    }
    bool resume_original_ { };
    bool resume_original_persistently_ { };
    std::optional<std::uint32_t> tail_call_address_;
    std::uint32_t deferred_arm_entry_ { };
    std::uint32_t entry_address_ { };
    std::uint16_t registration_id_ { };
    Continuation original_continuation_;
    std::function<bool()> pending_ready_;
    Continuation pending_completion_;
    HostCompletionTicket pending_ticket_;
    bool reparking_ { };
    bool pending_host_continuation_ { };
    std::span<const std::uint32_t> uniform_payload_ {};
    std::optional<std::array<std::uint32_t, 16>> saved_arguments_;
    enum class ReturnBoundary { LinkRegister, SavedProgramCounter };
    ReturnBoundary return_boundary_ { ReturnBoundary::LinkRegister };
};

class UserlandHleRegistry {
public:
    using Handler = std::function<void(UserlandHleCall&)>;

    enum class SymbolLookup { Image, ImageAndCacheLocals };
    enum class EntryPatch { Memory, InstructionFetch };
    // A device bridge remains active on either backend. Acceleration is
    // optional regardless of how the entry point would be patched.
    enum class RoutineKind { Bridge, Acceleration };
    enum class RoutinePolicy { AllowHostAcceleration, PreferFirmware };

    UserlandHleRegistry(AddressSpace& memory, Output& output,
        RoutinePolicy routine_policy = RoutinePolicy::AllowHostAcceleration);
    [[nodiscard]] RoutinePolicy routine_policy() const noexcept
    {
        return routine_policy_;
    }

    void compact_registrations();

    // Cache-local routines require explicit opt-in: discovering more symbols
    // must not silently patch additional firmware code (e.g. integrity-checked
    // modules). Exact registrations take precedence over prefix registrations.
    // Parallel handlers must defer before changing guest state and must not
    // publish continuations, install code, or access other tasks.
    void register_function(std::string_view image_suffix, std::string_view symbol,
        Handler handler, SymbolLookup lookup = SymbolLookup::Image,
        EntryPatch patch = EntryPatch::Memory,
        RoutineKind kind = RoutineKind::Bridge, bool parallel_safe = false);
    // Synchronous void bridge. Handlers consume only captured words,
    // without guest memory access, callbacks or scheduling. ContextFirst
    // allows up to three arguments plus an optional r0 context. Larger
    // signatures declare their exact arity excluding the context.
    enum class StateAbi { None, Direct, ContextFirst, Words4, Words5, Words6, Vector1, Vector2, Vector3, Vector4, Matrix4, Matrix2, Matrix3, MatrixPointer };
    void register_state_function(std::string_view image_suffix, std::string_view symbol,
        Handler handler, StateAbi abi = StateAbi::Direct);
    // Sites in one routine share a handler and a stable symbol-based rule key.
    // Locate each implementation within the symbol's Thumb instructions, then
    // verify it again before installing its instruction-fetch overlay.
    void register_thumb_instructions(std::string_view image_suffix,
        std::string_view symbol, std::vector<FirmwareRoutine> sites,
        Handler handler, RoutineKind kind = RoutineKind::Bridge);
    void register_call_gate(std::string image_suffix,
        std::function<void(UserlandHleCall&, const Handler&)> gate);
    void register_prefix(std::string_view image_suffix, std::string_view symbol_prefix,
        Handler handler, SymbolLookup lookup = SymbolLookup::Image,
        EntryPatch patch = EntryPatch::Memory,
        RoutineKind kind = RoutineKind::Bridge, bool parallel_safe = false);
    // Resolve a defined guest function for call_guest_function without patching
    // its entry point. This is for adapters that compose existing firmware
    // logic.
    void register_guest_function(std::string_view image_suffix, std::string_view symbol);
    // Resolve a defined guest data export without treating its contents as an
    // instruction or patching it. Shared-cache data pages are published when
    // their backing mapping is installed; standalone images use the same
    // symbol-location path as ordinary HLE dependencies.
    void register_guest_data_symbol(
        std::string_view image_suffix, std::string_view symbol);
    // Host service producers queue work for a specific guest run loop.
    // Delivery uses the same receive boundary as defer_guest_function.
    [[nodiscard]] bool queue_guest_function(std::string_view symbol,
        std::size_t processor, Handler setup, Handler completion = { });
    // Resolve a stripped Objective-C 1.x instance method by metadata name when
    // the image is mapped. This avoids firmware-version-specific addresses.
    void register_objc_instance_method(std::string image_suffix,
        std::string class_name, std::string selector,
        std::string diagnostic_name, Handler handler);
    // As above, but resolves the selector on the class's metaclass.
    void register_objc_class_method(std::string image_suffix,
        std::string class_name, std::string selector,
        std::string diagnostic_name, Handler handler);
    // Intercept a stripped routine at its preferred Mach-O virtual address.
    // Bit 0 selects Thumb. A predicate can verify the image before patching.
    void register_address(std::string image_suffix,
        std::uint32_t virtual_address, std::string diagnostic_name,
        Handler handler,
        std::function<bool(const MachOImage&)> matches_image = { });

    // Used by shared-cache mapping code to avoid parsing images that cannot
    // contribute an HLE/profile lookup.
    [[nodiscard]] bool needs_image_metadata(std::string_view image_path) const;
    // Standalone Mach-O data exports live in non-executable mappings. The
    // shared-region mapper uses this narrower query to install only those data
    // ranges that can satisfy an explicitly registered guest dependency.
    [[nodiscard]] bool needs_data_symbol_mapping(
        std::string_view image_path) const;

    // Build or acquire the immutable HLE lookup plan for one published dyld
    // cache generation. The plan contains semantic rule descriptors only;
    // process-local handlers and SVC IDs are bound when a mapping is installed.
    void prepare_shared_cache_plan(const DyldSharedCache& cache,
        ArmArchitectureVersion architecture = ArmArchitectureVersion::Armv6K);

    // Bind a validated mapping to the shared list of loaded paths and
    // return only image indices requiring patch or ABI installation.
    struct Installation {
        std::vector<std::string> paths;
        std::vector<std::size_t> actions;
    };
    std::shared_ptr<const Installation> prepare_installation(
        const DyldSharedCache&, std::uint32_t file, std::uint32_t address,
        std::uint32_t size, std::uint64_t offset, ArmArchitectureVersion);

    // Called after dyld has copied one file range into guest memory. Returns
    // the number of newly patched ARM entry points.
    [[nodiscard]] std::size_t install_mapped_image(Cpu& cpu,
        std::uint32_t process_id, const std::filesystem::path& image_path,
        std::uint32_t mapping_address, std::uint32_t mapping_size,
        std::uint64_t file_offset,
        ArmArchitectureVersion architecture = ArmArchitectureVersion::Armv6K,
        std::shared_ptr<const MachOImage> parsed_image = { });

    // Shared-cache images keep their Mach-O header and linkedit data in a
    // container file, while registration matching must use the image's logical
    // install name. The mapped cache text is MAP_PRIVATE/COW, so the same HLE
    // entry patching contract can be used without modifying the firmware file.
    [[nodiscard]] std::size_t install_mapped_shared_cache_image(Cpu& cpu,
        std::uint32_t process_id, std::string_view image_path,
        const std::filesystem::path& cache_path,
        std::uint64_t image_header_offset, std::uint32_t mapping_address,
        std::uint32_t mapping_size, std::uint64_t file_offset,
        const ContentIdentity& cache_identity,
        ArmArchitectureVersion architecture = ArmArchitectureVersion::Armv6K,
        std::shared_ptr<const MachOImage> parsed_image = { },
        std::optional<std::uint32_t> cache_file_index = { },
        std::optional<std::uint32_t> cache_image_index = { });

    // Resolve registered data exports carried by one mapped shared-cache file
    // range. This is separate from executable-image installation because dyld
    // maps cache data without execute permission and it must never be patched.
    [[nodiscard]] std::size_t resolve_mapped_shared_cache_data_symbols(
        const std::filesystem::path& cache_path, std::uint32_t mapping_address,
        std::uint32_t mapping_size, std::uint64_t file_offset);

    // Returns true only for a registered HLE SVC. The guest return path is
    // completed with ARM BX lr semantics after the handler returns.
    [[nodiscard]] bool try_dispatch_parallel(Cpu& cpu, std::uint32_t process_id,
        std::uint32_t svc_immediate);
    [[nodiscard]] bool dispatch(Cpu& cpu, std::uint32_t process_id,
        std::uint32_t svc_immediate, execution::RegisterCallBatch** calls = nullptr);
    void replay_register_calls(Cpu& cpu, std::uint32_t process_id, unsigned count);
    [[nodiscard]] bool has_deferred_guest_calls() const { return !deferred_guest_calls_.empty(); }

    [[nodiscard]] std::uint32_t intern_string(std::string_view value);
    [[nodiscard]] std::uint32_t allocate_data(
        std::size_t size, std::size_t alignment = alignof(std::max_align_t));
    [[nodiscard]] std::optional<std::uint32_t> symbol_address(
        std::string_view symbol) const;
    [[nodiscard]] bool image_loaded(std::string_view image_suffix) const;
    [[nodiscard]] bool image_loaded_beneath(std::string_view directory) const;
    void record_loaded_image(std::string image_path);

    // Host-backed devices use this one-shot return gate when they schedule a
    // firmware callback on an emulated thread. The callback still executes as
    // guest code; only its thread's final return is handled here.
    [[nodiscard]] std::optional<std::uint32_t> prepare_thread_callback_return(
        Cpu& cpu);
    [[nodiscard]] std::optional<std::uint32_t> prepare_one_shot_return(
        Cpu& cpu, std::uint32_t return_address, Handler completion);
    [[nodiscard]] bool bind_thread_callback(
        std::size_t processor, Handler completion);
    void unbind_thread_callback(std::size_t processor);

    // Reuse the same lifecycle-checked wait/continuation for a kernel syscall.
    // Its saved PC is already after SVC; completing it must never BX to LR.
    // Scalar arguments use the saved syscall register ABI, not the C stack.
    [[nodiscard]] bool run_kernel_operation(Cpu& cpu, std::uint32_t process_id,
        std::string_view operation, Handler handler);
    void set_pending_call_observer(std::function<void(std::size_t, bool)> observer)
    {
        pending_call_observer_ = std::move(observer);
    }
    [[nodiscard]] bool pending_call(std::size_t processor) const;
    [[nodiscard]] bool has_pending_calls() const;
    [[nodiscard]] bool pending_host_continuation(std::size_t processor) const;
    [[nodiscard]] bool pending_call_uses_host_wake(std::size_t processor) const;
    void set_pending_call_wake(std::function<void(std::size_t)> wake)
    {
        pending_call_wake_ = std::move(wake);
    }
    [[nodiscard]] bool pending_call_ready(std::size_t processor) const;
    [[nodiscard]] std::optional<std::uint64_t> pending_call_sequence(
        std::size_t processor) const;
    [[nodiscard]] HostCompletionTicket pending_call_ticket(std::size_t processor) const;
    [[nodiscard]] EventDelivery complete_pending_call(
        Cpu& cpu, std::uint32_t process_id, bool defer_siblings = false);
    template <class Visit> void visit_pending_calls(Visit visit) const
    {
        for (const auto& [slot, pending] : pending_host_calls_)
            visit(slot, pending.ready());
    }
    void cancel_pending_call(std::size_t processor);
    void cancel_pending_calls();
    void set_process_incarnation(std::uint64_t incarnation)
    {
        if (process_incarnation_ != incarnation)
            invalidate_image_queries();
        process_incarnation_ = incarnation;
    }

    void reset_mappings();
    void inherit_prepared_cache(const UserlandHleRegistry& parent);
    void inherit_mappings(const UserlandHleRegistry& parent);

private:
    friend class OpenGlesDispatchHle;
    friend class UserlandHleCall;

    struct Registration {
        // Most entries only need a symbol and a handler. Keep the uncommon
        // matching data out of every process's contiguous dispatch table.
        struct Metadata {
            std::optional<std::pair<std::string, std::string>> objc_instance_method;
            std::vector<FirmwareRoutine> thumb_instructions { };
            std::function<bool(const MachOImage&)> matches_image { };
        };
        [[nodiscard]] const Metadata& details() const
        {
            static const Metadata empty { };
            return metadata ? *metadata : empty;
        }

        std::uint16_t id { };
        std::string_view image_suffix;
        std::string_view symbol;
        bool prefix { };
        std::optional<std::uint32_t> virtual_address;
        std::unique_ptr<const Metadata> metadata;
        bool objc_class_method { };
        Handler handler;
        SymbolLookup lookup { SymbolLookup::Image };
        EntryPatch patch { EntryPatch::Memory };
        RoutineKind kind { RoutineKind::Bridge };
        StateAbi state_abi { StateAbi::None };
        bool parallel_safe { false };
        const std::function<void(UserlandHleCall&, const Handler&)>* gate {};
        mutable bool traced { false };
    };
    [[nodiscard]] static constexpr bool uses_instruction_overlay(EntryPatch patch)
    {
        return patch != EntryPatch::Memory;
    }
    [[nodiscard]] bool installs_registration(const Registration&) const noexcept;
    [[nodiscard]] static std::optional<std::uint32_t> thumb_instruction_offset(
        const FirmwareRoutine& site, const MachOImage& image,
        const MachSymbol& symbol, ArmArchitectureVersion architecture);
    struct ArgumentGuardPatch {
        FirmwareRoutine routine;
        std::vector<std::byte> instruction;
    };
    struct InstalledCall {
        std::uint16_t id { };
        std::string symbol;
        bool thumb { };
        std::vector<std::byte> original;
        std::uint8_t prefix_arguments { };
        std::uint32_t original_entry { };
        std::shared_ptr<const ArgumentGuardPatch> argument_guard_patch { };
        bool thumb_patchable_8 { }; // Eight-byte frontend jump fits in either instruction set.
    };
    struct CachedMappedSymbol {
        std::uint32_t symbol_index { };
        std::uint64_t file_offset { };
        std::uint16_t registration_id { };
        std::uint8_t patch_size { };
        bool guest_function { };
        bool guest_data_symbol { };
        bool patchable_8 { };
    };
    struct HleRuleKey {
        std::string image_suffix;
        std::string symbol;
        bool prefix { };
        std::optional<std::uint32_t> virtual_address;
        std::optional<std::pair<std::string, std::string>> objc_method;
        bool objc_class_method { };
        bool guest_function { };

        friend bool operator==(const HleRuleKey&, const HleRuleKey&) = default;
    };
    struct SharedHlePatch {
        std::uint32_t image_index { };
        std::uint32_t file_index { };
        std::uint64_t file_offset { };
        std::uint8_t patch_size { };
        bool thumb { };
        bool guest_function { };
        std::string symbol;
        std::optional<HleRuleKey> rule;
        bool patchable_8 { };
    };
    struct HleRuleView {
        std::string_view image_suffix;
        std::string_view symbol;
        bool prefix { };
        std::optional<std::uint32_t> virtual_address;
        std::optional<std::pair<std::string_view, std::string_view>>
            objc_method;
        bool objc_class_method { };
        bool guest_function { };
    };
    struct SharedHlePatchView {
        std::uint32_t image_index { };
        std::uint32_t file_index { };
        std::uint64_t file_offset { };
        std::uint8_t patch_size { };
        bool thumb { };
        bool guest_function { };
        std::string_view symbol;
        std::optional<HleRuleView> rule;
        bool patchable_8 { };
    };
    struct SharedHlePlan {
        ContentIdentity generation_identity;
        ArmArchitectureVersion architecture { };
        std::vector<SharedHlePatch> patches;
        // Sorted [begin,end) ranges in patches for each cache file. Consumers
        // lower-bound by file offset and never rescan unrelated images/files.
        std::map<std::uint32_t, std::pair<std::size_t, std::size_t>>
            file_ranges;

        // Artifact-loaded plans keep only fixed typed records and string/range
        // views into the read-only mmap. The owning vectors above are used only
        // while constructing a new plan in this process.
        [[nodiscard]] std::size_t patch_count() const noexcept;
        [[nodiscard]] SharedHlePatchView patch_view(std::size_t index) const;
        [[nodiscard]] std::optional<std::pair<std::size_t, std::size_t>>
        file_range(std::uint32_t file_index) const;
        // Build a second derived index so a mapped image only visits its own
        // shared-cache patches. The primary file range remains offset-sorted
        // for consumers that need to walk a whole cache member.
        void build_image_patch_index();
        [[nodiscard]] const std::vector<std::size_t>* patches_for_image(
            std::uint32_t file_index, std::uint32_t image_index) const;

    private:
        friend class UserlandHleRegistry;
        std::shared_ptr<const ImmutableArtifactView> artifact_view_;
        std::uint32_t mapped_patch_count_ { };
        std::uint32_t mapped_range_count_ { };
        std::uint64_t mapped_patch_records_offset_ { };
        std::uint64_t mapped_range_records_offset_ { };
        std::uint64_t mapped_string_offset_ { };
        std::uint64_t mapped_string_size_ { };
        std::map<std::pair<std::uint32_t, std::uint32_t>,
            std::vector<std::size_t>>
            image_patch_indices_;
    };

    [[nodiscard]] static std::shared_ptr<const SharedHlePlan>
    load_shared_plan_artifact(std::string_view plan_key,
        const ContentIdentity& generation_identity,
        ArmArchitectureVersion architecture);
    static void publish_shared_plan_artifact(
        std::string_view plan_key, const SharedHlePlan& plan);

    class ImageSymbolBindings;

    struct ParsedImageCacheEntry {
        ArmArchitectureVersion architecture { };
        ContentIdentity content_identity;
        std::shared_ptr<const MachOImage> image;
        std::uint64_t registration_generation { };
        std::vector<CachedMappedSymbol> mapped_symbols;
    };

    [[nodiscard]] Registration* select_registration(
        std::string_view image_path, std::string_view symbol);
    [[nodiscard]] const Registration* find_registration(std::uint16_t id) const;
    [[nodiscard]] const Registration* find_registration(
        const HleRuleKey& key) const;
    [[nodiscard]] const Registration* find_registration(
        const HleRuleView& key) const;
    [[nodiscard]] HleRuleKey rule_key(const Registration& registration) const;
    [[nodiscard]] static std::string rule_key_text(const HleRuleKey& key);
    [[nodiscard]] const ParsedImageCacheEntry& cached_image(
        std::string_view logical_image_path,
        const std::filesystem::path& source_path,
        std::optional<std::uint64_t> image_header_offset,
        std::optional<ContentIdentity> source_identity,
        ArmArchitectureVersion architecture,
        std::shared_ptr<const MachOImage> parsed_image = { });
    [[nodiscard]] std::size_t install_mapped_image_impl(Cpu& cpu,
        std::uint32_t process_id, std::string_view logical_image_path,
        const std::filesystem::path& source_path,
        std::optional<std::uint64_t> image_header_offset,
        std::optional<ContentIdentity> source_identity,
        std::uint32_t mapping_address, std::uint32_t mapping_size,
        std::uint64_t file_offset, ArmArchitectureVersion architecture,
        std::shared_ptr<const MachOImage> parsed_image = { },
        std::optional<std::uint32_t> cache_file_index = { },
        std::optional<std::uint32_t> cache_image_index = { });
    [[nodiscard]] std::uint32_t ensure_string_page();
    [[nodiscard]] std::optional<std::uint32_t> install_continuation(Cpu& cpu,
        std::uint32_t return_address,
        UserlandHleCall::Continuation continuation);
    [[nodiscard]] bool defer_guest_function(std::string_view symbol,
        std::size_t processor_id, bool wait_for_receive_boundary, Handler setup,
        Handler completion);
    [[nodiscard]] bool defer_guest_callback(std::uint32_t address,
        std::size_t processor_id, bool wait_for_receive_boundary, Handler setup,
        Handler completion);
    [[nodiscard]] bool deliver_deferred_guest_function(
        Cpu& cpu, std::uint32_t process_id, std::uint32_t svc_immediate);

    struct PendingHostCall {
        std::uint32_t process_id;
        std::uint64_t incarnation, mapping_generation, thread_generation;
        std::array<std::uint32_t, 16> registers, arguments;
        std::uint32_t cpsr;
        std::string symbol;
        std::uint8_t prefix_arguments;
        std::uint32_t entry_address;
        std::uint16_t registration_id;
        HostCompletionTicket ticket;
        bool host_continuation;
        bool host_wake;
        std::function<bool()> ready;
        Handler completion;
        UserlandHleCall::ReturnBoundary return_boundary {
            UserlandHleCall::ReturnBoundary::LinkRegister };
    };
    void park_call(UserlandHleCall& call);
    void add_registration(Registration registration);
    void invoke(UserlandHleCall& call, const Registration& registration);
    execution::RegisterCallBatch* register_calls(
        const Registration& registration, std::uint32_t entry,
        std::optional<std::uint32_t> required_r0);
    bool finish_call(UserlandHleCall& call);
    std::map<std::string, std::function<void(UserlandHleCall&, const Handler&)>, std::less<>>
        call_gates_;
    std::function<void(std::size_t, bool)> pending_call_observer_;
    std::function<void(std::size_t)> pending_call_wake_;
    std::map<std::size_t, PendingHostCall> pending_host_calls_;
    std::map<std::size_t, std::uint64_t> host_call_thread_generations_;
    std::uint64_t process_incarnation_ { }, mapping_generation_ { 1 };

    struct PendingContinuation {
        std::uint32_t return_address { };
        UserlandHleCall::Continuation handler;
    };
    struct DeferredGuestCall {
        std::uint32_t address { };
        std::size_t processor_id { };
        bool wait_for_receive_boundary { };
        bool thumb { };
        Handler setup;
        Handler completion;
    };

    struct SharedCacheDataSymbol {
        std::string cache_path;
        std::uint64_t file_offset { };
        std::string symbol;
    };

    struct PreparedSharedCache;
    struct SharedInstalledCall {
        std::uint64_t file_offset;
        std::uint16_t id;
        bool thumb, thumb_patchable_8;
        std::uint8_t original_size;
        std::array<std::byte, 4> original;
        std::string_view symbol;
    };
    struct SharedCallExtent {
        std::uint32_t base, size, file;
        std::uint64_t offset;
        std::shared_ptr<const PreparedSharedCache> prepared;
    };
    std::vector<SharedCallExtent> shared_calls_;
    std::set<std::uint32_t> removed_calls_;
    const SharedInstalledCall* shared_call(std::uint32_t address) const;
    std::optional<InstalledCall> installed_call(std::uint32_t address) const;
    bool has_call(std::uint32_t address) const;
    void remove_call(std::uint32_t address);
    std::shared_ptr<PreparedSharedCache> build_prepared_cache(const DyldSharedCache& cache,
        std::shared_ptr<const SharedHlePlan> plan, bool& complete);
    std::shared_ptr<const void> configuration_;
    std::uint64_t configuration_generation_ {};

    [[nodiscard]] std::vector<SharedCacheDataSymbol> prepare_shared_cache_data_symbols(
        const DyldSharedCache& cache, ArmArchitectureVersion architecture, bool& complete);

    AddressSpace& memory_;
    Output& output_;
    const RoutinePolicy routine_policy_;
    // Only registration names are shared. Handlers capture per-task state.
    struct RegistrationNames;
    std::shared_ptr<RegistrationNames> registration_names_;
    std::vector<Registration> registrations_;
    using RegistrationKey = std::pair<std::string_view, std::string_view>;
    struct RegistrationHash {
        std::size_t operator()(const RegistrationKey& key) const noexcept;
    };
    using RegistrationSet = std::unordered_set<RegistrationKey, RegistrationHash>;
    RegistrationSet exact_names_, guest_function_names_, guest_data_names_;
    std::size_t indexed_registrations_ { };
    void register_dependency(std::string_view image, std::string_view symbol,
        RegistrationSet& names, std::vector<std::pair<std::string, std::string>>& entries);
    std::vector<std::pair<std::string, std::string>> guest_functions_;
    std::vector<std::pair<std::string, std::string>> guest_data_symbols_;
    std::shared_ptr<const PreparedSharedCache> prepared_cache_;
    std::uint64_t registration_generation_ { };
    std::uint64_t shared_hle_plan_registration_generation_ { };
    execution::RegisterCallBatch register_calls_;
    std::string register_calls_image_;

    // Fork publishes an immutable snapshot. Never infer mutability from
    // a reference count while another task can be detaching.
    template <typename Entries>
    class MappingSnapshot {
        struct Storage {
            Entries entries;
            std::atomic<bool> shared { false };
        };
        std::shared_ptr<Storage> storage_ { std::make_shared<Storage>() };

    public:
        MappingSnapshot() = default;
        MappingSnapshot(const MappingSnapshot&) = delete;
        MappingSnapshot& operator=(const MappingSnapshot&) = delete;

        [[nodiscard]] const Entries& read() const noexcept { return storage_->entries; }
        [[nodiscard]] Entries& write()
        {
            if (storage_->shared.load(std::memory_order_acquire)) {
                auto detached = std::make_shared<Storage>();
                detached->entries = read();
                storage_ = std::move(detached);
            }
            return storage_->entries;
        }
        void inherit(const MappingSnapshot& parent) noexcept
        {
            parent.storage_->shared.store(true, std::memory_order_release);
            storage_ = parent.storage_;
        }
        void reset() { storage_ = std::make_shared<Storage>(); }
        [[nodiscard]] std::shared_ptr<const Storage> pin_shared() const noexcept
        {
            return storage_->shared.load(std::memory_order_acquire) ? storage_ : nullptr;
        }
    };
    MappingSnapshot<std::map<std::string, ParsedImageCacheEntry, std::less<>>> parsed_image_cache_;
    using InstalledCallMap = std::map<std::uint32_t, InstalledCall>;
    // The GL frontend also publishes local call sites. Keep its map operations
    // on the same detach path as ordinary HLE installation.
    struct InstalledCalls : MappingSnapshot<InstalledCallMap> {
        const InstalledCall& at(std::uint32_t address) const { return read().at(address); }
        InstalledCall& operator[](std::uint32_t address) { return write()[address]; }
        void erase(std::uint32_t address) { write().erase(address); }
        void insert_or_assign(std::uint32_t address, InstalledCall call)
        {
            write().insert_or_assign(address, std::move(call));
        }
    } installed_calls_;
    [[nodiscard]] const InstalledCallMap& installed_calls() const noexcept
    {
        return installed_calls_.read();
    }
    [[nodiscard]] InstalledCallMap& mutable_installed_calls()
    {
        return installed_calls_.write();
    }
    // Only hits with the registration's exact symbol are cached. Retain no
    // map nodes, symbol views or handlers across a guest call.
    struct DispatchEntry {
        std::uint32_t address;
        std::uint16_t id;
        std::uint8_t prefix_arguments;
        bool thumb;
    };
    std::array<DispatchEntry, 512> dispatch_cache_ { };
    std::map<std::tuple<std::uint16_t, std::string, std::uint8_t>,
        std::uint32_t>
        callable_aliases_;
    struct SymbolBinding {
        std::uint32_t address;
        // Data-only exports have no instruction mode.
        std::optional<bool> thumb;
        bool operator==(const SymbolBinding&) const = default;
    };
    struct InstalledSymbol {
        std::string name;
        SymbolBinding binding;
        std::size_t name_hash {};
    };
    // Each index entry aliases a row in an immutable per-mapping table.
    // A fork shares the entire index until the next publication.
    struct SymbolIndex : std::vector<std::shared_ptr<const InstalledSymbol>> {
        SymbolIndex() = default;
        SymbolIndex(const SymbolIndex& other)
            : vector(other), slots(other.slots), mask(other.mask) { }

        // A published index stays immutable even after the last fork detaches.
        std::atomic<bool> shared_on_fork { false };
        // Open addressing with one-based row numbers. Rows and slots are
        // published together and shared by forks.
        std::vector<std::uint32_t> slots;
        std::size_t mask {};
        static std::size_t slot_count(std::size_t rows);
        void rebuild(std::size_t capacity = 0);
        [[nodiscard]] std::size_t slot_for(std::string_view name, std::size_t hash) const;
    };
    std::uint64_t symbol_generation_ {};
    std::shared_ptr<SymbolIndex> installed_symbols_;
    SymbolIndex& mutable_installed_symbols();
    [[nodiscard]] const SymbolBinding* binding(std::string_view name) const;
    struct SymbolBatch {
        UserlandHleRegistry& registry;
        // Names are borrowed from the image or patch queues until commit.
        std::unordered_map<std::string_view, SymbolBinding> changes;
        const SymbolBinding* find(std::string_view name) const;
        bool data(std::string_view name, std::uint32_t address);
        void commit();
    };
    struct ImageSuffixHash {
        using is_transparent = void;
        std::size_t operator()(std::string_view suffix) const noexcept
        {
            return std::hash<std::string_view> {}(suffix);
        }
    };
    void invalidate_image_queries();
    std::uint64_t loaded_image_generation_ {};
    MappingSnapshot<std::set<std::string, std::less<>>> loaded_images_;
    std::vector<std::shared_ptr<const Installation>> installations_;
    mutable std::unordered_map<std::string, bool, ImageSuffixHash, std::equal_to<>>
        image_loaded_cache_;
    std::map<std::string, std::uint32_t, std::less<>> interned_strings_;
    std::uint32_t string_page_ { };
    std::uint32_t string_cursor_ { };
    std::set<std::uint32_t> data_pages_;
    std::uint32_t data_cursor_ { };
    [[nodiscard]] bool owns_trampoline(std::uint32_t address) const;
    [[nodiscard]] std::optional<std::uint32_t> allocate_trampoline(Cpu& cpu,
        std::uint32_t& cursor, std::uint32_t limit, std::span<const std::byte> code);
    std::map<std::uint32_t, AddressSpace::MappingObservation> trampoline_pages_;
    std::map<std::uint32_t, std::uint32_t> persistent_trampolines_;
    std::uint32_t persistent_trampoline_cursor_ { 0x60000000U };
    std::map<std::uint32_t, PendingContinuation> pending_continuations_;
    std::deque<DeferredGuestCall> deferred_guest_calls_;
    std::map<std::string, std::uint32_t, std::less<>> arm_call_images_;
    std::vector<std::uint32_t> available_continuation_trampolines_;
    std::uint32_t continuation_trampoline_cursor_ { 0x61000000U };
    std::uint32_t thread_callback_return_address_ { };
    std::map<std::size_t, Handler> pending_thread_callbacks_;
    // Keep one diagnostic per concrete intercepted symbol. A flat call-count
    // limit hid late framework activity after early startup repeatedly called
    // only a few functions.
    std::set<std::string, std::less<>> traced_symbols_;
};

struct UserlandHleStats {
    std::uint64_t generation_plan_builds { };
    std::uint64_t generation_plan_hits { };
    std::uint64_t generation_plan_artifact_builds { };
    std::uint64_t generation_plan_artifact_hits { };
    std::uint64_t image_plan_builds { };
    std::uint64_t image_plan_hits { };
    std::uint64_t relevant_images { };
    std::uint64_t expected_patches { };
    std::uint64_t installed_patches { };
    std::uint64_t batch_applies { };
    std::uint64_t invalidation_ranges { };
    std::uint64_t batch_failures { };
};

[[nodiscard]] UserlandHleStats userland_hle_stats() noexcept;

} // namespace ilemu
