// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace ilemu {
class UserlandHleRegistry;

// Implement the decoder transport used by VideoToolbox's native H264H4 plug-in.
void register_vxd390_video_hle(UserlandHleRegistry& registry);
} // namespace ilemu
