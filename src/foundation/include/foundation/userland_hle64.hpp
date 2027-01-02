// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "foundation/cpu64.hpp"

#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ilemu {
class AddressSpace64;
class UserlandHleRegistry64;

// AAPCS64 public-call adapter. Its gates replace instruction fetch only;
// original executable/data bytes and unhandled functions retain their meaning.
class UserlandHleCall64 {
public:
    using Continuation = std::function<void(UserlandHleCall64&)>;
    [[nodiscard]] std::uint64_t argument(std::size_t index) const;
    [[nodiscard]] std::uint64_t result() const;
    [[nodiscard]] std::uint32_t process_id() const;
    [[nodiscard]] AddressSpace64& memory() const;
    [[nodiscard]] std::uint64_t intern_string(std::string_view value);
    void set_return(std::uint64_t value);
    void resume_original();
    [[nodiscard]] bool tail_call_guest_function(
        std::uint64_t address, std::span<const std::uint64_t> arguments);
    [[nodiscard]] bool call_guest_function(std::uint64_t address,
        std::span<const std::uint64_t> arguments, Continuation continuation);

private:
    friend class UserlandHleRegistry64;
    struct Context {
        std::uint64_t entry;
        Arm64State original;
    };
    UserlandHleCall64(UserlandHleRegistry64&, std::uint32_t thread,
        std::shared_ptr<const Context>, bool completion);
    enum class Action { Original, Return, Guest };
    UserlandHleRegistry64& registry_;
    std::uint32_t thread_;
    std::shared_ptr<const Context> context_;
    Action action_;
};

class UserlandHleRegistry64 {
public:
    static constexpr std::uint32_t call_svc = 0xfa;
    enum class LeafResult { Declined, Completed };
    // Declining leaves must leave guest state and memory untouched.
    using LeafHandler = std::function<LeafResult(AddressSpace64&, Cpu64&, Arm64State&)>;
    [[nodiscard]] bool register_leaf(std::uint64_t entry, LeafHandler handler);
    [[nodiscard]] bool try_dispatch_leaf(std::uint32_t svc);
    using Handler = UserlandHleCall64::Continuation;
    UserlandHleRegistry64(
        AddressSpace64& memory, Cpu64& cpu, std::uint32_t process_id = 0);
    ~UserlandHleRegistry64();
    UserlandHleRegistry64(const UserlandHleRegistry64&) = delete;
    UserlandHleRegistry64& operator=(const UserlandHleRegistry64&) = delete;

    [[nodiscard]] bool register_function(std::uint64_t entry, Handler handler);
    // Set tried_leaf only after try_dispatch_leaf declined this same SVC.
    [[nodiscard]] bool dispatch(std::uint32_t svc, std::uint32_t thread, bool tried_leaf = false);
    void prepare_thread(std::uint32_t thread);
    void forget_thread(std::uint32_t thread);
    void inherit_mappings(const UserlandHleRegistry64& parent,
        std::uint32_t parent_thread = 0, std::uint32_t child_thread = 0);
    [[nodiscard]] std::size_t size() const { return handlers_.size() + leaves_.size(); }

private:
    friend class UserlandHleCall64;
    struct Pending {
        std::shared_ptr<const UserlandHleCall64::Context> context;
        Handler continuation;
    };
    [[nodiscard]] std::uint64_t intern_string(std::string_view value);
    [[nodiscard]] bool call_guest(UserlandHleCall64&, std::uint64_t address,
        std::span<const std::uint64_t> arguments, Handler continuation);
    void finish(UserlandHleCall64&);

    AddressSpace64& memory_;
    Cpu64& cpu_;
    std::uint32_t process_id_;
    struct LeafEntry {
        std::uint64_t entry;
        LeafHandler handler;
    };
    std::vector<LeafEntry> leaves_;
    std::map<std::uint64_t, Handler> handlers_;
    std::map<std::uint32_t, std::uint64_t> original_instructions_;
    std::map<std::uint32_t, std::vector<Pending>> pending_;
    std::map<std::string, std::uint64_t, std::less<>> strings_;
    std::uint64_t string_page_ { };
    std::size_t string_offset_ { };
    std::uint64_t return_gate_ { };
};
} // namespace ilemu
