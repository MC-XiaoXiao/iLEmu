/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "seatbelt_profile.hpp"

#include "foundation/code_signature.hpp"

#include <algorithm>
#include <bitset>
#include <map>
#include <string>
#include <sys/stat.h>
#include <utility>
#include <vector>

namespace ilemu::bsd::sandbox {
namespace {
    constexpr std::size_t maximum_path = 1024;
    constexpr std::size_t node_size = 8;
    constexpr std::size_t header_size = 6;

    std::uint8_t byte(std::span<const std::byte> data, std::size_t offset)
    {
        return std::to_integer<std::uint8_t>(data[offset]);
    }

    std::uint16_t word(std::span<const std::byte> data, std::size_t offset)
    {
        return static_cast<std::uint16_t>(
            byte(data, offset) | (byte(data, offset + 1) << 8U));
    }

    std::uint32_t dword(std::span<const std::byte> data, std::size_t offset)
    {
        return word(data, offset) |
            (static_cast<std::uint32_t>(word(data, offset + 2)) << 16U);
    }

    // Individual policies store regexes as version 3 automata. Retain their
    // byte-oriented semantics without falling back to a host regex dialect.
    enum class RegexOperation {
        Invalid, Byte, Begin, End, Any, Split, Jump, Range, Accept
    };

    struct RegexInstruction {
        RegexOperation operation { RegexOperation::Invalid };
        std::uint16_t next { };
        std::uint16_t branch { };
        std::uint8_t value { };
        std::bitset<256> characters;
    };

    using Regex = std::vector<RegexInstruction>;

    std::optional<Regex> decode_regex(
        std::span<const std::byte> bytes, std::size_t offset)
    {
        constexpr std::size_t regex_header_size = 10;
        if (offset > bytes.size() || bytes.size() - offset < regex_header_size)
            return std::nullopt;
        const auto size = dword(bytes, offset);
        const auto length = word(bytes, offset + 8);
        if (size != 6U + length || size > bytes.size() - offset - 4 ||
            dword(bytes, offset + 4) != 0x0300'0000U || length == 0 || length > 1024)
            return std::nullopt;
        const auto code = bytes.subspan(offset + regex_header_size, length);
        Regex instructions(length);
        for (std::size_t pc = 0; pc < code.size();) {
            auto& instruction = instructions[pc];
            const auto op = byte(code, pc);
            std::size_t width = 1;
            switch (op) {
            case 0x02:
                instruction.operation = RegexOperation::Byte;
                width = 2;
                break;
            case 0x19:
                instruction.operation = RegexOperation::Begin;
                break;
            case 0x29:
                instruction.operation = RegexOperation::End;
                break;
            case 0x09:
                instruction.operation = RegexOperation::Any;
                break;
            case 0x2f:
                instruction.operation = RegexOperation::Split;
                width = 3;
                break;
            case 0x15:
            case 0xf5:
                instruction.operation = RegexOperation::Accept;
                width = 2;
                break;
            default:
                if ((op & 0xfU) == 0xbU && (op >> 4U) != 0) {
                    instruction.operation = RegexOperation::Range;
                    width = 1 + 2 * (op >> 4U);
                } else if ((op & 0xfU) == 0xaU) {
                    instruction.operation = RegexOperation::Jump;
                    width = 3;
                } else {
                    return std::nullopt;
                }
                break;
            }
            if (width > code.size() - pc)
                return std::nullopt;
            instruction.next = static_cast<std::uint16_t>(pc + width);
            if (instruction.operation == RegexOperation::Byte) {
                instruction.value = byte(code, pc + 1);
            } else if (instruction.operation == RegexOperation::Range) {
                // Each pair describes an inclusive byte interval, wrapping
                // at 255 for inverted classes. The high nibble is the count.
                for (std::size_t i = 1; i < width; i += 2) {
                    const auto first = byte(code, pc + i);
                    const auto last = byte(code, pc + i + 1);
                    if (first == last + 1)
                        return std::nullopt;
                    for (auto ch = first; ; ++ch) {
                        instruction.characters.set(ch);
                        if (ch == last)
                            break;
                    }
                }
            } else if (instruction.operation == RegexOperation::Split ||
                       instruction.operation == RegexOperation::Jump) {
                instruction.branch = word(code, pc + 1);
            } else if (instruction.operation == RegexOperation::Accept) {
                instruction.value = byte(code, pc + 1);
                if (instruction.value != (op == 0x15 ? 0U : 0xffU))
                    return std::nullopt;
            }
            pc += width;
        }
        const auto is_instruction = [&](std::size_t pc) {
            return pc < instructions.size() &&
                instructions[pc].operation != RegexOperation::Invalid;
        };
        bool accepts = false;
        for (const auto& instruction : instructions) {
            const auto op = instruction.operation;
            if (op == RegexOperation::Invalid)
                continue;
            accepts |= op == RegexOperation::Accept;
            if (op != RegexOperation::Accept && op != RegexOperation::Jump &&
                !is_instruction(instruction.next))
                return std::nullopt;
            if ((op == RegexOperation::Split || op == RegexOperation::Jump) &&
                !is_instruction(instruction.branch))
                return std::nullopt;
        }
        return accepts ? std::optional { std::move(instructions) } : std::nullopt;
    }

    std::optional<bool> regex_matches(const Regex& instructions, std::string_view value)
    {
        std::vector<bool> visited(instructions.size() * (value.size() + 1));
        using State = std::pair<std::size_t, std::size_t>;
        std::vector<State> pending { { 0, 0 } };
        while (!pending.empty()) {
            const auto [instruction_index, text_index] = pending.back();
            pending.pop_back();
            const auto state = text_index * instructions.size() + instruction_index;
            if (visited[state])
                continue;
            visited[state] = true;
            const auto& instruction = instructions[instruction_index];
            const auto op = instruction.operation;
            if (op == RegexOperation::Accept) {
                // Only an ordinary accept establishes a match. A tagged
                // terminal (f5 ff) cannot grant access on its own.
                if (instruction.value != 0)
                    return std::nullopt;
                return true;
            }
            if (op == RegexOperation::Split || op == RegexOperation::Jump)
                pending.emplace_back(instruction.branch, text_index);
            if (op == RegexOperation::Jump)
                continue;
            if (op == RegexOperation::Split ||
                (op == RegexOperation::Begin && text_index == 0) ||
                (op == RegexOperation::End && text_index == value.size())) {
                pending.emplace_back(instruction.next, text_index);
                continue;
            }
            if (text_index == value.size())
                continue;
            const auto ch = static_cast<std::uint8_t>(value[text_index]);
            if (op == RegexOperation::Any ||
                (op == RegexOperation::Byte && ch == instruction.value) ||
                (op == RegexOperation::Range && instruction.characters.test(ch))) {
                pending.emplace_back(instruction.next, text_index + 1);
            }
        }
        return false;
    }

    enum class Filter : std::uint8_t {
        Path = 0x01,
        FileMode = 0x04,
        PosixIpcName = 0x05,
        GlobalName = 0x06,
        LocalName = 0x07,
        NetworkControlName = 0x0a,
        SignalTarget = 0x0e,
        UserClientClass = 0x11,
        Extension = 0x17,
        ExtensionClass = 0x18,
        DebugMode = 0x1a,
        PreferenceDomain = 0x1c,
        VnodeType = 0x1d,
        EntitlementLoad = 0x1e,
        EntitlementCompareBool = 0x1f,
        InformationType = 0x22,
        PathRegex = 0x81,
        PosixIpcNameRegex = 0x85,
        GlobalNameRegex = 0x86,
        LocalNameRegex = 0x87,
        ExtensionClassRegex = 0x98,
    };

    struct Rule {
        bool terminal;
        Filter filter;
        std::uint16_t operand;
        std::uint16_t match;
        std::uint16_t miss;
        bool subpath { };
        bool entitlement_enabled { };
        std::string literal;
    };

    bool decode_literal(Rule& rule, std::span<const std::byte> bytes,
        std::size_t minimum)
    {
        const auto offset = rule.operand * node_size;
        if (offset < minimum || offset > bytes.size() ||
            bytes.size() - offset < 5)
            return false;
        const auto length = dword(bytes, offset);
        // Extension and entitlement keys are plain C strings, including the
        // terminator in the length. Other literals start with a match type.
        if (rule.filter == Filter::Extension || rule.filter == Filter::EntitlementLoad) {
            if (length < 2 || length > maximum_path || length > bytes.size() - offset - 4 ||
                byte(bytes, offset + 4 + length - 1) != 0)
                return false;
            rule.literal.assign(reinterpret_cast<const char*>(bytes.data() + offset + 4), length - 1);
            return rule.literal.find('\0') == std::string::npos;
        }
        const auto type = byte(bytes, offset + 4);
        if (length == 0 || length > bytes.size() - offset - 5 ||
            length >= maximum_path ||
            (type != 0 && (type != 1 || rule.filter != Filter::Path)))
            return false;
        const auto* text = reinterpret_cast<const char*>(bytes.data() + offset + 5);
        rule.literal.assign(text, length);
        rule.subpath = type == 1;
        return rule.literal.find('\0') == std::string::npos;
    }

    std::optional<bool> match_string(
        std::optional<std::string_view> value, const Rule& rule)
    {
        if (!value)
            return std::nullopt;
        return *value == rule.literal ||
            (rule.subpath && value->starts_with(rule.literal) &&
                (rule.literal.ends_with('/') ||
                    (*value)[rule.literal.size()] == '/'));
    }
} // namespace

struct SeatbeltProfile::Policy {
    std::map<std::string, std::uint16_t, std::less<>> roots;
    std::vector<Rule> rules;
    std::vector<Regex> regexes;
};

SeatbeltProfile::SeatbeltProfile(std::shared_ptr<const Policy> policy,
    std::string_view firmware_signing_identifier)
    : policy_ { std::move(policy) }
    , firmware_signing_identifier_ { firmware_signing_identifier }
{
}

std::shared_ptr<const SeatbeltProfile> SeatbeltProfile::decode_individual(
    std::span<const std::byte> bytes, std::span<const std::string_view> operations,
    std::span<const std::byte> entitlements)
{
    if (operations.empty() || operations.size() > 512 ||
        operations.front() != "default" || bytes.size() < header_size ||
        bytes.size() > 64U * 1024U || word(bytes, 0) > 1)
        return { };
    const auto first_rule = (header_size + 2 * operations.size() + node_size - 1) / node_size;
    const auto regex_table = word(bytes, 2);
    const auto regex_count = word(bytes, 4);
    const auto data_start = regex_table * node_size + regex_count * sizeof(std::uint16_t);
    if (first_rule >= regex_table || regex_table - first_rule > 512 ||
        regex_count > 32 || data_start > bytes.size())
        return { };

    auto policy = std::make_shared<Policy>();
    for (std::size_t index = 0; index < regex_count; ++index) {
        const auto offset =
            word(bytes, regex_table * node_size + index * 2) * node_size;
        if (offset < data_start)
            return { };
        auto regex = decode_regex(bytes, offset);
        if (!regex)
            return { };
        policy->regexes.push_back(std::move(*regex));
    }

    policy->rules.reserve(regex_table - first_rule);
    const auto rule_index = [&](std::uint16_t raw) -> std::optional<std::uint16_t> {
        if (raw < first_rule || raw >= regex_table)
            return std::nullopt;
        return static_cast<std::uint16_t>(raw - first_rule);
    };
    for (std::size_t offset = first_rule * node_size;
         offset < regex_table * node_size; offset += node_size) {
        const auto type = byte(bytes, offset);
        if (type > 1)
            return { };
        Rule rule {
            .terminal = type == 1U,
            .filter = static_cast<Filter>(byte(bytes, offset + 1)),
            .operand = word(bytes, offset + 2),
            .match = 0,
            .miss = 0,
            .literal = { },
        };
        if (rule.terminal) {
            // Accept only a plain allow, a plain deny and a deny with
            // reporting flag 4. Authorization uses the low decision bit.
            if (rule.operand != 0 && rule.operand != 1 && rule.operand != 5)
                return { };
        } else {
            const auto match = rule_index(word(bytes, offset + 4));
            const auto miss = rule_index(word(bytes, offset + 6));
            if (!match || !miss)
                return { };
            rule.match = *match;
            rule.miss = *miss;
            switch (rule.filter) {
            case Filter::Path:
            case Filter::PosixIpcName:
            case Filter::GlobalName:
            case Filter::LocalName:
            case Filter::NetworkControlName:
            case Filter::Extension:
            case Filter::ExtensionClass:
            case Filter::EntitlementLoad:
            case Filter::UserClientClass:
            case Filter::PreferenceDomain:
            case Filter::InformationType:
                if (!decode_literal(rule, bytes, data_start))
                    return { };
                break;
            case Filter::VnodeType:
                if (rule.operand != 1 && rule.operand != 2 && rule.operand != 5)
                    return {};
                break;
            case Filter::DebugMode:
                if (rule.operand != 0)
                    return {};
                break;
            case Filter::FileMode:
                if (rule.operand > 0xfffU)
                    return { };
                break;
            case Filter::PathRegex:
            case Filter::PosixIpcNameRegex:
            case Filter::GlobalNameRegex:
            case Filter::LocalNameRegex:
            case Filter::ExtensionClassRegex:
                if (rule.operand >= policy->regexes.size())
                    return { };
                break;
            case Filter::EntitlementCompareBool:
            case Filter::SignalTarget:
                if (rule.operand != 1U)
                    return { };
                break;
            default:
                return { };
            }
        }
        policy->rules.push_back(std::move(rule));
    }

    enum class Visit { New, Active, Done };
    std::vector<Visit> visited(policy->rules.size());
    const auto validate = [&](const auto& visit, std::size_t index) -> bool {
        if (visited[index] != Visit::New)
            return visited[index] == Visit::Done;
        visited[index] = Visit::Active;
        const auto& rule = policy->rules[index];
        if (!rule.terminal && (!visit(visit, rule.match) || !visit(visit, rule.miss)))
            return false;
        visited[index] = Visit::Done;
        return true;
    };
    for (std::size_t index = 0; index < operations.size(); ++index) {
        const auto operation = operations[index];
        const auto root = rule_index(word(bytes, header_size + index * 2));
        // Validate even the roots of operations that this ABI does not
        // expose. An unnamed operation can never be requested or granted.
        if (!root || !validate(validate, *root) ||
            (!operation.empty() && !policy->roots.emplace(operation, *root).second))
            return { };
    }
    const auto& default_rule = policy->rules[policy->roots.at("default")];
    if (!default_rule.terminal || (default_rule.operand & 1U) == 0 ||
        !std::ranges::all_of(visited, [](auto state) { return state == Visit::Done; }))
        return { };
    // Fold each supported entitlement load and boolean test into a single
    // branch. An absent key and a false value must share the failure path.
    for (auto& rule : policy->rules) {
        if (rule.terminal || rule.filter != Filter::EntitlementLoad)
            continue;
        const auto& test = policy->rules[rule.match];
        if (test.terminal || test.filter != Filter::EntitlementCompareBool ||
            test.miss != rule.miss)
            return {};
        rule.entitlement_enabled = !entitlements.empty() &&
            CodeSignature::has_boolean_entitlement(entitlements, rule.literal.c_str());
        rule.match = test.match;
    }
    return std::shared_ptr<const SeatbeltProfile>(new SeatbeltProfile(std::move(policy)));
}

Decision SeatbeltProfile::decide(const Request& request) const
{
    const auto entry = policy_->roots.find(request.operation);
    if (entry == policy_->roots.end() ||
        (request.guest_path && request.guest_path->size() >= maximum_path))
        return Decision::Unavailable;
    auto index = entry->second;
    for (std::size_t depth = 0; depth < policy_->rules.size(); ++depth) {
        const auto& rule = policy_->rules[index];
        if (rule.terminal)
            return (rule.operand & 1U) == 0 ? Decision::Allow : Decision::Deny;
        std::optional<bool> matched;
        switch (rule.filter) {
        case Filter::Path:
            matched = match_string(request.guest_path, rule);
            break;
        case Filter::PathRegex:
            if (request.guest_path)
                matched = regex_matches(policy_->regexes[rule.operand], *request.guest_path);
            break;
        case Filter::ExtensionClass:
            matched = match_string(request.extension_class, rule);
            break;
        case Filter::ExtensionClassRegex:
            if (request.extension_class && request.extension_class->size() < maximum_path)
                matched = regex_matches(policy_->regexes[rule.operand], *request.extension_class);
            break;
        case Filter::Extension:
        case Filter::DebugMode:
            // Labelled ARM64 processes cannot consume extensions yet, and
            // the guest kernel does not run with sandbox debugging enabled.
            matched = false;
            break;
        case Filter::EntitlementLoad:
            matched = rule.entitlement_enabled;
            break;
        case Filter::EntitlementCompareBool:
            return Decision::Unavailable;
        case Filter::NetworkControlName:
            matched = request.network_control_name == rule.literal;
            break;
        case Filter::VnodeType:
            if (request.file_mode && (*request.file_mode & S_IFMT)) {
                matched = (rule.operand == 1 && S_ISREG(*request.file_mode)) ||
                    (rule.operand == 2 && S_ISDIR(*request.file_mode)) ||
                    (rule.operand == 5 && S_ISLNK(*request.file_mode));
            } else if (request.known_missing_vnode) {
                matched = false;
            }
            break;
        case Filter::FileMode:
            if (request.file_mode)
                matched = (*request.file_mode & rule.operand) == rule.operand;
            else if (request.known_missing_vnode)
                matched = false;
            break;
        case Filter::GlobalName:
            matched = request.local_name ? false : match_string(request.global_name, rule);
            break;
        case Filter::LocalName:
            matched = request.global_name ? false : match_string(request.local_name, rule);
            break;
        case Filter::GlobalNameRegex:
        case Filter::LocalNameRegex: {
            const bool global = rule.filter == Filter::GlobalNameRegex;
            const auto name = global ? request.global_name : request.local_name;
            if (global ? request.local_name : request.global_name)
                matched = false;
            else if (name && name->size() < maximum_path)
                matched = regex_matches(policy_->regexes[rule.operand], *name);
            break;
        }
        case Filter::PosixIpcNameRegex:
            if (request.posix_ipc_name && request.posix_ipc_name->size() < maximum_path)
                matched = regex_matches(policy_->regexes[rule.operand], *request.posix_ipc_name);
            break;
        case Filter::PosixIpcName:
            matched = match_string(request.posix_ipc_name, rule);
            break;
        case Filter::UserClientClass:
            matched = match_string(request.user_client_class, rule);
            break;
        case Filter::SignalTarget:
            matched = request.signal_self;
            break;
        case Filter::PreferenceDomain:
            matched = match_string(request.preference_domain, rule);
            break;
        case Filter::InformationType:
            matched = match_string(request.information_type, rule);
            break;
        }
        if (!matched)
            return Decision::Unavailable;
        index = *matched ? rule.match : rule.miss;
    }
    return Decision::Unavailable;
}

} // namespace ilemu::bsd::sandbox
