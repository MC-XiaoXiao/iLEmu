/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "emit/address_cache.hpp"
#include "address_displacements.hpp"
#include "address_register_scopes.hpp"
#include <memory_resource>
#include <optional>
#include <vector>

namespace ilemu::execution::arm64 {
// Compile-scoped finite ranges after a base is formed inside a recorded path.
// Every cached pointer is established by an original, checked memory access.
class AddressSegments {
public:
    struct Access {
        unsigned id;
        AddressCache::Key key;
        std::int64_t first, end;
        std::int32_t first_coefficient, last_coefficient;
        std::optional<unsigned> stride;
        // Static segments share the first eligible access as a host anchor.
        std::int32_t offset;
    };
    explicit AddressSegments(std::pmr::memory_resource* memory)
        : groups_(memory), active_(memory), accesses_(memory), registers_(memory) { }
    void observe(unsigned step, const arm::Instruction&,
        const std::optional<AddressCache::Key>&);
    void finish(unsigned steps);
    const Access* find(unsigned step, const AddressCache::Key&) const;
    void guard(oaknut::VectorCodeGenerator&, const Access&, oaknut::Label&) const;
    const AddressRegisterScopes& registers() const { return registers_; }

private:
    struct Use {
        unsigned step;
        AddressCache::Key key;
        std::int32_t constant, coefficient;
    };
    struct Group {
        AddressDisplacements offsets;
        std::pmr::vector<Use> uses;
        std::optional<unsigned> stride;
        AddressRegisterPlan::Builder registers;
        bool register_safe = false;
        explicit Group(std::pmr::memory_resource* memory) : uses(memory) { }
    };
    std::pmr::vector<Group> groups_;
    std::pmr::vector<unsigned> active_;
    std::pmr::vector<std::optional<Access>> accesses_;
    AddressRegisterScopes registers_;
};
}
