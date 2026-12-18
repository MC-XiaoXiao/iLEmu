// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Describe texture filtering, addressing and sampling state.

#pragma once

#include "graphics/gles_abi.hpp"
#include "graphics/gles_resources.hpp"

#include <compare>
#include <cstdint>

namespace ilemu {

struct GlesSamplerState {
    std::uint32_t min_filter { gles_abi::nearest_mipmap_linear };
    std::uint32_t mag_filter { gles_abi::linear };
    std::uint32_t wrap_s { gles_abi::repeat };
    std::uint32_t wrap_t { gles_abi::repeat };

    float max_anisotropy { 1.0F };
    float lod_bias { };

    auto operator<=>(const GlesSamplerState&) const = default;

    [[nodiscard]] static bool linear_filter(std::uint32_t filter)
    {
        return filter == gles_abi::linear ||
               filter == gles_abi::linear_mipmap_nearest ||
               filter == gles_abi::linear_mipmap_linear;
    }

    [[nodiscard]] static GlesSamplerState from_parameters(
        const GlesResourceStore::TextureParameters& texture, bool rectangle)
    {
        // Sampler::set validates the values before they enter the store.
        return {
            rectangle && !texture.min_filter_set ? gles_abi::linear : texture.min_filter,
            texture.mag_filter,
            rectangle && !texture.wrap_s_set ? gles_abi::clamp_to_edge : texture.wrap_s,
            rectangle && !texture.wrap_t_set ? gles_abi::clamp_to_edge : texture.wrap_t,
            texture.max_anisotropy,
        };
    }
};

} // namespace ilemu
