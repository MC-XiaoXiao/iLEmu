/* SPDX-License-Identifier: MPL-2.0 */
#include "kernel/kernel.hpp"
#include "../support.hpp"

namespace ilemu {
void CompatibilityKernel::prepare_process_image(Cpu& cpu, std::string path,
    std::vector<std::string> arguments, std::uint32_t invalid_image_error,
    ProcessImageCommit commit)
{
    auto preparation = process_image_preparer_
        ? process_image_preparer_->prepare(std::move(path),
              working_directory(cpu.processor_id()), std::move(arguments))
        : nullptr;
    if (!preparation) {
        bsd_error(cpu, darwin::error::no_memory);
        return;
    }
    auto& record = thread_wait_record(cpu.processor_id());
    record.continuation = PendingProcessImage { preparation, invalid_image_error, std::move(commit) };
    shared_state_->waitq.assert_wait(record, wait_completions_, WaitKind::ProcessImage,
        { WaitKind::ProcessImage, reinterpret_cast<std::uintptr_t>(preparation.get()) });
    preparation->subscribe(host_completions_, { record.processor, record.generation });
    bsd_success(cpu, 0);
    cpu.halt(Dynarmic::HaltReason::UserDefined5);
}

} // namespace ilemu
