// SPDX-License-Identifier: GPL-3.0-or-later
//
// Describe the kernel identity values exposed to guest software.

#include "device_state/darwin_kernel_identity.hpp"
#include "foundation/build_info.hpp"

namespace ilemu {

DarwinKernelIdentity::DarwinKernelIdentity(
    std::string_view darwin_release, std::string_view ios_build)
    : name { "darwin" + std::string { darwin_release } },
      operating_system_release { darwin_release },
      version { "Darwin Kernel Version " + operating_system_release +
                " (iLEmu): " + std::string { BuildInfo::current().timestamp } +
                "; " + std::string { BuildInfo::current().user } +
                ":iLEmu-" + std::string { BuildInfo::current().version } },
      build_version { ios_build }
{
}

} // namespace ilemu
