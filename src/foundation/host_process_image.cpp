/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "foundation/host_process_image.hpp"
#include "foundation/executable_catalog.hpp"
#include "foundation/application_display.hpp"
#include "foundation/rootfs_path_resolver.hpp"

#include <thread>

namespace ilemu {
namespace {
    constexpr std::size_t maximum_pending_images = 64;
}
struct HostProcessImagePreparer::Admission {
    explicit Admission(std::shared_ptr<std::atomic<std::size_t>> counter)
        : count { std::move(counter) }
    {
        this->count->fetch_add(1, std::memory_order_relaxed);
    }
    ~Admission() { count->fetch_sub(1, std::memory_order_release); }
    std::shared_ptr<std::atomic<std::size_t>> count;
};

void ProcessImagePreparation::watch(std::function<void()> notify)
{
    std::lock_guard lock { mutex_ };
    if (!ready())
        notify_ = std::move(notify);
}

HostProcessImagePreparer::HostProcessImagePreparer(std::filesystem::path rootfs,
    ArmArchitectureVersion architecture, ExecutableCatalog* catalog,
    std::function<void()> wake, bool reliable)
    : rootfs_ { std::move(rootfs) }, architecture_ { architecture }, catalog_ { catalog }
    , wake_ { std::move(wake) }, reliable_ { reliable && bool(wake_) }
    , worker_ { HostResourceBudget { .worker_count = std::thread::hardware_concurrency() >= 4 ? 2U : 1U } }
{
}
HostProcessImagePreparer::~HostProcessImagePreparer() { worker_.wait_idle(); }

std::shared_ptr<ProcessImagePreparation> HostProcessImagePreparer::prepare(
    std::string path, std::filesystem::path working_directory,
    std::vector<std::string> arguments)
{
    // One serial kernel producer. The lease covers queued, active and completed
    // results, including cancelled queue entries until the worker visits them.
    if (admitted_->load(std::memory_order_acquire) >= maximum_pending_images)
        return { };
    auto admission = std::make_shared<Admission>(admitted_);
    auto preparation = std::make_shared<ProcessImagePreparation>();
    preparation->admission_ = admission;
    const auto task = worker_.submit(HostWorkKind::Maintenance, std::nullopt,
        [pending = std::weak_ptr { preparation }, admission = std::move(admission),
            // Snapshot the copy-on-write index on the coordinator before refresh.
            catalog = catalog_ ? std::optional { *catalog_ } : std::nullopt,
            rootfs = rootfs_, architecture = architecture_, wake = wake_,
            path = std::move(path), cwd = std::move(working_directory),
            arguments = std::move(arguments)]() mutable {
            auto request = pending.lock();
            if (!request)
                return;
            try {
                const auto host = RootfsPathResolver { rootfs }.resolve(path, cwd);
                std::error_code error;
                if (!std::filesystem::is_regular_file(host, error)) {
                    request->error_ = 2; // ENOENT, matching exec/PATH lookup.
                } else {
                    if (std::filesystem::path { path }.is_relative())
                        path = (std::filesystem::path { "/" } /
                            host.lexically_relative(rootfs)).generic_string();
                    auto image = prepare_resolved_process_image(rootfs, architecture,
                        catalog ? &*catalog : nullptr, std::move(path), host, std::move(arguments));
                    // Copies and PIE slides retain the same signature once_flag.
                    static_cast<void>(image.executable.code_signature());
                    static_cast<void>(application_display_metadata(rootfs, image.executable_path));
                    request->image_ = std::move(image);
                }
            } catch (const std::exception&) {
                request->error_ = 8; // ENOEXEC
            }
            std::function<void()> notify;
            {
                std::lock_guard lock { request->mutex_ };
                request->ready_.store(true, std::memory_order_release);
                notify = std::move(request->notify_);
            }
            if (notify)
                notify();
            if (wake)
                wake();
        });
    return task ? preparation : nullptr;
}
} // namespace ilemu
