/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "execution/native_memory.hpp"
#include "execution/run.hpp"
#include <cstddef>
#include <functional>
#include <memory>

namespace ilemu {
class AddressSpace;
class ArmCpuModel;
struct MemoryFault;

struct ExecutionMemoryPolicy {
    bool permits_unaligned = true;
    std::uint32_t pc_store_offset = 8;
};

// Runtime bridge for independent executors. Owns bounded opaque view metadata,
// never an executor or host frontend. Backing references live only in leases.
// One execution owner uses a source; other AddressSpaces may share its pages.
// Concurrent guest lanes must use AddressSpace parallel policy. Serialized
// schedulers synchronize shared-write tracking before entering any executor.
class ExecutionMemory final : public execution::InstructionSource,
                              public execution::MemoryAccess,
                              public execution::NativeMemory {
public:
    ExecutionMemory(AddressSpace&, const ArmCpuModel&,
        ExecutionMemoryPolicy = { }, std::size_t maximum_views = 4096);
    ~ExecutionMemory() override;
    [[nodiscard]] static std::optional<std::uint32_t>
    native_runner_pid(const AddressSpace&, bool* reused = nullptr);
    std::unique_ptr<execution::InstructionLease> acquire_code_lease(
        std::uint32_t pc, bool thumb) override;
    execution::MemoryAccess* data_memory() noexcept override { return this; }
    execution::NativeMemory* native_memory() noexcept override { return this; }
    void with_native_memory(void*, LeaseCallback) override;
    std::unique_ptr<execution::NativeMemoryLease> acquire_native_memory() override;
    std::unique_ptr<execution::NativeSoftwareAssistLease>
    acquire_native_software_assist() override;
    std::shared_ptr<const execution::CodeIdentity>
    instruction_model_identity() const noexcept override;
    execution::ThumbArithmeticProfile
    thumb_arithmetic_profile() const noexcept override;
    execution::ThumbMemoryProfile thumb_memory_profile() const noexcept override;
    execution::AdvancedSimdProfile advanced_simd_profile() const noexcept override;
    execution::VfpRegisterProfile vfp_register_profile() const noexcept override;
    execution::VfpInstructionProfile vfp_instruction_profile() const noexcept override;
    execution::ArmInstructionProfile arm_instruction_profile() const noexcept override;
    execution::IntegerDivideProfile integer_divide_profile() const noexcept override;
    execution::AluPcWriteProfile alu_pc_write_profile() const noexcept override;
    execution::FloatingExceptionProfile floating_exception_profile() const noexcept override;
    std::optional<execution::MemoryFault> prepare_instruction_fetch(
        std::uint32_t, unsigned) override;
    execution::InstructionRegion instruction_region(
        std::uint32_t) const override;
    std::optional<std::uint16_t> fetch16(std::uint32_t) override;
    std::optional<std::uint32_t> fetch32(std::uint32_t) override;
    std::uint64_t ticks_for_instruction(
        std::uint32_t, std::uint32_t) const override;
    bool supports_mixed_instruction_timing() const noexcept override { return true; }
    std::uint64_t ticks_for_instruction(
        bool thumb, std::uint32_t address, std::uint32_t word) const override;
    execution::DirectMemory direct_memory() override;
    bool try_write_leased(std::uint32_t, std::span<const std::byte>) override;
    std::unique_ptr<execution::ExclusiveMonitor> create_exclusive_monitor() override;
    execution::MemoryRead read(std::uint32_t, execution::AccessSize) override;
    std::optional<execution::MemoryFault> write(
        std::uint32_t, execution::AccessSize, std::uint32_t) override;
    std::optional<execution::MemoryRead> exchange(
        std::uint32_t, execution::AccessSize, std::uint32_t) override;
    [[nodiscard]] std::size_t instruction_view_count() const noexcept;
    // Checked write observation for runtime debugging. Setting an observer
    // suppresses direct stores; it is invoked only after a successful write.
    using WriteObserver = std::function<void(
        std::uint32_t address, unsigned size, std::uint32_t value)>;
    void set_write_observer(WriteObserver);
    std::optional<ilemu::MemoryFault> take_fault();

private:
    class Impl;
    std::shared_ptr<Impl> impl_;
};
}
