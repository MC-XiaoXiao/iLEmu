// SPDX-License-Identifier: GPL-3.0-or-later
//
// Expose the virtual DNS configuration through the guest resolver
// boundary.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/configd/blob/configd-137.3/dnsinfo/dnsinfo.h

#pragma once

namespace ilemu {

class UserlandHleRegistry;

// Supplies the firmware mDNSResponder with the deterministic virtual DNS
// endpoint without creating resolver files inside the guest root filesystem.
void register_dns_configuration_hle(UserlandHleRegistry& registry);

} // namespace ilemu
