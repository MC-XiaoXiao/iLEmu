// SPDX-License-Identifier: MPL-2.0
#include "kernel/process_table_boundary.hpp"
#include <cassert>
#include <thread>

int main(int argc, char**)
{
    ilemu::KernelSharedState state { ilemu::DarwinVersion { ilemu::DarwinGeneration::Ios6 } };
    if (argc > 1) {
        // The test runner requires SIGABRT: a deferred guest lane cannot
        // acquire the kernel boundary, even if no other lane holds its mutex.
        const ilemu::GuestKernelPhase parallel_guest { true };
        const ilemu::ProcessTableBoundary forbidden { state };
        return 0;
    }
    {
        const ilemu::ProcessTableBoundary outer { state };
        const ilemu::ProcessTableBoundary nested { state };
        assert(ilemu::ProcessTableBoundary::owns(state));
        assert(state.kernel_commit_owner == std::this_thread::get_id());
    }
    assert(!ilemu::ProcessTableBoundary::owns(state));
    assert(state.kernel_commit_owner == std::thread::id {});
    unsigned commits {};
    const auto commit = [&] {
        for (unsigned i = 0; i < 100; ++i) {
            const ilemu::ProcessTableBoundary boundary { state };
            assert(state.kernel_commit_owner == std::this_thread::get_id());
            ++commits;
        }
    };
    std::thread first { commit }, second { commit };
    first.join();
    second.join();
    assert(commits == 200);
    assert(state.kernel_commit_owner == std::thread::id {});
}
