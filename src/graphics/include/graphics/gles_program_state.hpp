// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Manage guest-visible GLES shader, program and uniform state.

#pragma once

#include "graphics/gles_program_interface_profile.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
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

        void compile()
        {
            compiled = source.find("void main") != std::string::npos;
        }
    };

    enum class Scalar { Float, Int, UInt };
    struct UniformValue {
        std::string name;
        std::uint32_t type { }, count { }, columns { 1 }, rows { 1 };
        bool array { }, sampler { }, boolean { };
        // Exactly one vector is populated, in column-major array order.
        std::vector<float> values;
        std::vector<std::int32_t> integers;
        std::vector<std::uint32_t> unsigned_values;
        // Legacy locations (type == 0) have no reflected shape.
        std::size_t value_count { };
        std::optional<std::int32_t> integer;
        std::uint64_t revision { 1 };

        void write_floats(std::span<const float>, std::size_t first = 0);
        [[nodiscard]] std::uint32_t components() const
        {
            return columns * rows;
        }
    };
    using ActiveVariable = GlesProgramInterfaceProfile::Variable;

    using UniformBlock = GlesProgramInterfaceProfile::UniformBlock;
    using FragmentLocations = std::map<std::string, std::int32_t, std::less<>>;
    struct BinaryState {
        struct Value {
            std::uint32_t type;
            std::vector<std::uint32_t> words;
        };
        std::map<std::string, std::uint32_t, std::less<>> bindings;
        std::map<std::string, Value, std::less<>> values;
    };

    // Locations are assigned in increasing order at link time. Pack them
    // contiguously and share the immutable snapshot with queued draws.
    struct Program;
    class Uniforms {
        friend struct Program;
        friend class GlesProgramState;
        using Entry = std::pair<std::int32_t, UniformValue>;
        struct Entries {
            std::vector<Entry> values;
            std::uint64_t revision { 1 };
        };
        std::shared_ptr<Entries> entries_;
        const Entries& read() const
        {
            static const Entries empty;
            return entries_ ? *entries_ : empty;
        }
        Entries& write()
        {
            if (!entries_)
                entries_ = std::make_shared<Entries>();
            else if (entries_.use_count() != 1)
                entries_ = std::make_shared<Entries>(*entries_);
            return *entries_;
        }
    public:
        auto begin() const { return read().values.begin(); }
        auto end() const { return read().values.end(); }
        bool empty() const { return read().values.empty(); }
        auto size() const { return read().values.size(); }
        std::uint64_t revision() const { return read().revision; }
        // A retained snapshot forces every subsequent write to detach.
        // Independent programs can have equal numeric revisions after a fork.
        bool same_snapshot(const Uniforms& other) const noexcept
        {
            return entries_ == other.entries_;
        }
        void clear() { entries_.reset(); }
        auto upper_bound(std::int32_t location) const
        {
            return std::ranges::upper_bound(read().values, location, {}, &Entry::first);
        }
        auto find(std::int32_t location) const
        {
            const auto it = std::ranges::lower_bound(read().values, location, {}, &Entry::first);
            return it != end() && it->first == location ? it : end();
        }
        void emplace(std::int32_t location, UniformValue value)
        {
            auto& entries = write();
            auto& values = entries.values;
            const auto it = std::ranges::lower_bound(values, location, {}, &Entry::first);
            if (it == values.end() || it->first != location) {
                auto inserted = values.emplace(it, location, std::move(value));
                inserted->second.revision = ++entries.revision;
            }
        }
        // ARM64 uploads edit a reflected location directly. Detach before
        // returning the reference and invalidate both EGL revision checks.
        UniformValue& at(std::int32_t location)
        {
            auto& entries = write();
            auto& values = entries.values;
            const auto it = std::ranges::lower_bound(values, location, {}, &Entry::first);
            if (it == values.end() || it->first != location)
                throw std::out_of_range { "unknown GLES uniform location" };
            it->second.revision = ++entries.revision;
            return it->second;
        }
        UniformValue& operator[](std::int32_t location)
        {
            auto& entries = write().values;
            auto it = std::ranges::lower_bound(entries, location, {}, &Entry::first);
            if (it == entries.end() || it->first != location)
                it = entries.emplace(it, location, UniformValue {});
            return it->second;
        }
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

        // Only locations are stable across copies of the program. Always
        // resolve against this program's current values, including after fork.
        struct DrawUniforms {
            using Location = std::optional<std::int32_t>;
            Location vertex_matrix, texture0;
            std::array<Location, gles_abi::texture_unit_count> transforms, scales;
        };
        DrawUniforms draw_uniforms;
        [[nodiscard]] const UniformValue* uniform_at(DrawUniforms::Location location) const
        {
            if (!location)
                return nullptr;
            const auto value = uniforms.find(*location);
            return value == uniforms.end() ? nullptr : &value->second;
        }

        std::vector<std::uint32_t> shaders;
        std::map<std::string, std::uint32_t, std::less<>> attributes;
        // Programmable compositor draws ask for the profile's conventional
        // attributes on every frame. Keep those resolved locations beside the
        // linked program while retaining the map for arbitrary API queries.
        DrawAttributes draw_attributes;
        std::map<std::string, std::int32_t, std::less<>> uniform_locations;
        Uniforms uniforms;
        // ARM64 driver locations are dense and assigned in query order.
        // Keep indices, never pointers into a copied or relinked program.
        struct UniformReflection {
            std::uint32_t type, size, element;
            bool array;
            std::int32_t base_location;
        };
        std::vector<UniformReflection> reflected_locations;
        [[nodiscard]] std::int32_t remember_reflected_location(std::string_view base,
            std::uint32_t type, std::uint32_t size, std::uint32_t element, bool array);
        [[nodiscard]] UniformReflection* reflection(std::int32_t location)
        {
            return static_cast<std::size_t>(location) < reflected_locations.size()
                ? &reflected_locations[static_cast<std::size_t>(location)] : nullptr;
        }
        std::string vertex_source, fragment_source;
        [[nodiscard]] bool has_executable() const
        {
            return native_execution || !vertex_source.empty() ||
                   !fragment_source.empty();
        }
        std::uint32_t bindings { };
        bool validated { };
        GlesProgramInterfaceProfile interface_profile;
        std::vector<ActiveVariable> active_attributes;
        std::vector<ActiveVariable> active_uniforms;
        std::vector<UniformBlock> uniform_blocks;
        FragmentLocations fragment_locations;
        using SampledUnits = std::array<bool, gles_abi::programmable_texture_unit_count>;
        SampledUnits sampled_units_ {};
        // Updated with sampled_units_ on link, restoration and sampler writes.
        SampledUnits rectangle_units {}, extra_texture_banks {};
        void refresh_sampled_units();
        [[nodiscard]] const SampledUnits& sampled_units() const { return sampled_units_; }
        [[nodiscard]] std::vector<std::byte> binary() const;
        [[nodiscard]] bool load_binary(
            std::span<const std::byte> data, BinaryState& saved);
        void restore_values(const BinaryState& saved);
        bool separable { };
        bool linked_separable { };
        bool binary_retrievable_hint { };
        bool linked { };
        bool native_execution { };
        bool deferred_cpu_compatible { };
        std::string info_log;
        bool delete_pending { };

        [[nodiscard]] std::int32_t remember_uniform_location(std::string_view name);
        std::uint32_t pending_feedback_mode { gles_abi::interleaved_attribs };
        std::vector<std::string> pending_feedback_varyings;
        std::uint32_t feedback_mode { gles_abi::interleaved_attribs };
        std::vector<ActiveVariable> feedback_varyings;
    };

    void reset();
    const auto& linked_mask() const { return linked_mask_; }
    void refresh_linked_mask(std::uint32_t name);

    [[nodiscard]] std::uint32_t create_shader(std::uint32_t type);
    [[nodiscard]] std::uint32_t create_shader(std::uint32_t type, std::uint32_t name);
    [[nodiscard]] Shader* shader(std::uint32_t name);
    [[nodiscard]] const Shader* shader(std::uint32_t name) const;
    [[nodiscard]] bool is_shader(std::uint32_t name) const
    {
        return shaders_.contains(name);
    }
    void delete_shader(std::uint32_t name);

    [[nodiscard]] std::uint32_t create_program();
    [[nodiscard]] std::uint32_t create_program(std::uint32_t name);
    [[nodiscard]] Program* program(std::uint32_t name);
    [[nodiscard]] const Program* program(std::uint32_t name) const;
    [[nodiscard]] bool is_program(std::uint32_t name) const
    {
        return programs_.contains(name);
    }
    void delete_program(std::uint32_t name);
    [[nodiscard]] bool unbind(std::uint32_t name);
    [[nodiscard]] bool detach_shader(
        std::uint32_t program, std::uint32_t shader);
    void initialize_uniforms(Program& program);
    void reflect_sources(std::uint32_t name);
    void validate(Program& program, std::uint32_t units);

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
    [[nodiscard]] bool set_uniform(std::uint32_t program, std::int32_t location,
        std::int32_t value);
    [[nodiscard]] bool set_uniform(std::uint32_t program, std::int32_t location,
        Scalar scalar, std::uint32_t columns, std::uint32_t rows,
        std::span<const std::uint32_t> words, bool transpose);
    [[nodiscard]] const UniformValue* uniform(
        std::uint32_t program, std::string_view name) const;
    [[nodiscard]] const UniformValue* uniform_at(std::uint32_t program,
        std::int32_t location, std::size_t& offset) const;
    [[nodiscard]] std::string_view shader_source(
        std::uint32_t program, std::uint32_t type) const;

private:
    [[nodiscard]] std::uint32_t allocate_object_name();
    void collect_deleted_shaders();

    std::array<std::uint32_t, 32> linked_mask_ {};
    std::uint64_t uniform_revision_ { 1 };
    std::map<std::uint32_t, Shader> shaders_;
    std::map<std::uint32_t, Program> programs_;
    std::uint32_t next_object_name_ { 1U };
};

} // namespace ilemu
