// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Manage guest-visible GLES shader, program and uniform state.

#pragma once

#include "graphics/gles_program_interface_profile.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <bitset>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ilemu {

// Owns the API-visible GLES2 shader/program objects. Shader execution remains
// in the existing renderer; this store only preserves the declarations and
// values needed to adapt conventional programmable inputs to that pipeline.
class GlesProgramState {
public:
    static constexpr std::size_t maximum_uniform_components = 4096U;
    struct Shader {
        std::uint32_t type { };
        std::string source;
        bool compiled { };
        bool delete_pending { };
    };

    struct Uniform {
        std::string name;
        std::vector<float> values;
        std::size_t value_count { };
        std::optional<std::int32_t> integer;
        std::vector<std::int32_t> integers;
        std::uint32_t integer_components { };
        std::uint32_t type {}, length { 1 };
        bool array {};
        [[nodiscard]] bool boolean() const { return type >= 0x8b56 && type <= 0x8b59; }
    };

    struct ActiveVariable {
        std::string name;
        std::uint32_t type { };
        std::uint32_t size { 1U };
    };

    struct Program {
        struct DrawAttributes {
            std::optional<std::uint32_t> position;
            std::optional<std::uint32_t> color;
            std::array<std::optional<std::uint32_t>,
                gles_abi::texture_unit_count>
                textures;
            std::array<std::optional<std::uint32_t>,
                gles_abi::texture_unit_count>
                matrix_textures;
            std::optional<std::uint32_t> filter_coordinate;
        };

        std::vector<std::uint32_t> shaders;
        std::map<std::string, std::uint32_t, std::less<>> attributes;
        // Programmable compositor draws ask for the profile's conventional
        // attributes on every frame. Keep those resolved locations beside the
        // linked program while retaining the map for arbitrary API queries.
        DrawAttributes draw_attributes;
        std::map<std::string, std::int32_t, std::less<>> uniform_locations;
        using Uniforms = std::map<std::int32_t, Uniform>;
        std::shared_ptr<Uniforms> uniforms = std::make_shared<Uniforms>();
        Uniforms& writable_uniforms()
        {
            if (uniforms.use_count() != 1)
                uniforms = std::make_shared<Uniforms>(*uniforms);
            return *uniforms;
        }
        using Samplers = std::bitset<2 * gles_abi::programmable_texture_unit_count>;
        Samplers samplers = Samplers().set();
        std::uint64_t layout_revision { 1 }, sampler_revision { 1 }, uniform_revision { 1 };
        void refresh_samplers();
        GlesProgramInterfaceProfile interface_profile;
        std::vector<ActiveVariable> active_attributes;
        std::vector<ActiveVariable> active_uniforms;
        bool linked { };
        bool native_execution { };
        std::string info_log;
        bool delete_pending { };
    };

    void reset();

    [[nodiscard]] std::uint32_t create_shader(std::uint32_t type);
    [[nodiscard]] Shader* shader(std::uint32_t name);
    [[nodiscard]] const Shader* shader(std::uint32_t name) const;
    void delete_shader(std::uint32_t name);

    [[nodiscard]] std::uint32_t create_program();
    [[nodiscard]] Program* program(std::uint32_t name);
    [[nodiscard]] const Program* program(std::uint32_t name) const;
    void delete_program(std::uint32_t name);

    [[nodiscard]] bool attach_shader(
        std::uint32_t program, std::uint32_t shader);
    [[nodiscard]] bool bind_attribute(
        std::uint32_t program, std::uint32_t index, std::string name);
    [[nodiscard]] bool link(std::uint32_t program);
    // Rebuild locations after a host renderer has supplied reflected
    // attributes for native GLSL execution.
    void refresh_draw_attributes(std::uint32_t program);
    [[nodiscard]] std::optional<std::uint32_t> attribute(
        std::uint32_t program, std::string_view name) const;
    [[nodiscard]] std::int32_t uniform_location(
        std::uint32_t program, std::string_view name);
    [[nodiscard]] std::uint32_t validate_uniform(std::uint32_t program,
        std::int32_t location, std::size_t components, std::int32_t& count,
        bool integer, bool matrix) const;
    [[nodiscard]] bool set_uniform(std::uint32_t program, std::int32_t location,
        std::span<const float> values);
    [[nodiscard]] bool set_uniform(
        std::uint32_t program, std::int32_t location, std::int32_t value);
    [[nodiscard]] bool set_integers(std::uint32_t program, std::int32_t location,
        std::span<const std::int32_t> values, std::uint32_t components);
    [[nodiscard]] const Uniform* uniform(
        std::uint32_t program, std::string_view name) const;
    [[nodiscard]] std::string_view shader_source(
        std::uint32_t program, std::uint32_t type) const;

private:
    void collect_deleted_shaders();

    std::map<std::uint32_t, Shader> shaders_;
    std::map<std::uint32_t, Program> programs_;
    std::uint32_t next_shader_ { 1U };
    std::uint32_t next_program_ { 1U };
};

} // namespace ilemu
