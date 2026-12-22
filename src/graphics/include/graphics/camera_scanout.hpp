// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "graphics/host_graphics.hpp"
#include "graphics/surface_store.hpp"

namespace ilemu {

// A single published hardware video plane and the immutable, premultiplied
// graphics above it. The presenter never reads a guest mapping or a mutable
// layer to refresh this scanout.
struct CameraScanout {
    CameraPreview preview;
    std::uint32_t width, height;
    HostRectangle source, destination;
    HostRotation rotation;
    std::uint32_t background;
    std::shared_ptr<HostSurface> overlay;
    std::shared_ptr<HostSurfacePresentationLease> overlay_lease;
    // With a flattened GL panel, preserve later guest draws above the
    // camera by restoring their covered regions from the submitted image.
    std::vector<HostRectangle> controls { };
};

} // namespace ilemu
