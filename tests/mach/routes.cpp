#include "mach/mig_kobject_routes.hpp"
#include <array>
#include <cassert>
using namespace ilemu;
int main()
{
    using namespace mach_ipc;
    assert(kobject_routine(1000U) == KobjectRoutine::Clock);
    assert(kobject_routine(3200U) == KobjectRoutine::PortQueries);
    assert(kobject_routine(4807U) == KobjectRoutine::VmCopy);
    assert(kobject_routine(3800U) == KobjectRoutine::VmRegion);
    assert(kobject_routine(3616U) == KobjectRoutine::ThreadPolicy);
    assert(kobject_routine(0xffff'ffffU) == KobjectRoutine::Unknown);
    assert(kobject_routine(0U) == KobjectRoutine::Unknown);
    assert(kobject_routine(3228U) == KobjectRoutine::PortContext);
    assert(kobject_routine(3229U) == KobjectRoutine::PortContext);
    std::array<bool,
        static_cast<std::size_t>(KobjectRoutine::ThreadPolicy) + 1U>
        routes { };
    assert(kobject_routine(4800U) == KobjectRoutine::VmAllocate);
    assert(kobject_routine(4801U) == KobjectRoutine::VmDeallocate);
    assert(kobject_routine(4802U) == KobjectRoutine::VmProtect);
    for (std::uint32_t identifier = 0U; identifier < 10000U; ++identifier)
        routes[static_cast<std::size_t>(kobject_routine(identifier))] = true;
    for (const auto reachable : routes)
        assert(reachable);
}
