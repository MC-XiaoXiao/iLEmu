// SPDX-License-Identifier: MPL-2.0
#pragma once

#include "foundation/code_signature.hpp"

namespace ilemu {

// Only call with a signature returned by CodeSignature::inspect and the
// resolved path of the inspected vnode, never the caller's guest spelling.
inline bool trusted_platform_code(const PlatformTrustCache& cache,
    const CodeSignature& signature, const std::filesystem::path& rootfs,
    const std::filesystem::path& resolved)
{
    if (cache.size() != 0)
        return cache.contains(signature.hash);

    // With no kernel trust list, the extracted system volume is the trust
    // boundary. The data volume cannot confer platform identity.
    const auto relative = resolved.lexically_relative(rootfs);
    const auto& path = relative.native();
    return signature.covered_bytes != 0 && !relative.empty() &&
        path != "." && path != ".." && !path.starts_with("../") &&
        path != "private/var" && !path.starts_with("private/var/");
}

} // namespace ilemu
