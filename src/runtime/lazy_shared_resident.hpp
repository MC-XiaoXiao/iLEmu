// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>

namespace ilemu::runtime_detail::lazy_shared_resident {
    struct Binding {
        std::shared_ptr<const void> storage;
        std::shared_ptr<const void> worker;
        const void* context;
        const void* gate;
        std::uint64_t publication;
        bool inverted;
    };

    class Hints {
    public:
        [[nodiscard]] std::uint64_t sequence(
            const Binding& binding, std::optional<std::uint64_t> generation)
        {
            if (!generation)
                return 0;
            const std::lock_guard guard(mutex_);
            for (const auto& entry : entries_) {
                if (entry.context == binding.context && entry.gate == binding.gate &&
                    entry.publication == binding.publication && entry.generation == generation &&
                    entry.inverted == binding.inverted && entry.worker.lock() == binding.worker &&
                    entry.storage.lock() == binding.storage) {
                    return entry.sequence;
                }
            }
            return 0;
        }

        void remember(const Binding& binding, std::uint64_t generation, std::uint64_t sequence)
        {
            const std::lock_guard guard(mutex_);
            for (auto& entry : entries_) {
                if (entry.storage.lock() == binding.storage) {
                    entry = make_entry(binding, generation, sequence);
                    return;
                }
            }
            entries_[next_] = make_entry(binding, generation, sequence);
            next_ = (next_ + 1) % entries_.size();
        }

        void discard_context(const void* context)
        {
            const std::lock_guard guard(mutex_);
            for (auto& entry : entries_) {
                if (entry.context == context)
                    entry = {};
            }
        }

    private:
        struct Entry {
            std::weak_ptr<const void> storage, worker;
            const void* context {};
            const void* gate {};
            std::uint64_t publication {}, generation {}, sequence {};
            bool inverted {};
        };

        static Entry make_entry(const Binding& binding, std::uint64_t generation, std::uint64_t sequence)
        {
            return { binding.storage, binding.worker, binding.context, binding.gate,
                binding.publication, generation, sequence, binding.inverted };
        }

        std::mutex mutex_;
        std::array<Entry, 16> entries_ {};
        std::size_t next_ {};
    };

    inline Hints& hints()
    {
        // Runtime teardown can publish the last accepted batch during static
        // shutdown. Retain only weak references and sixteen fixed metadata slots.
        static auto* instance = new Hints();
        return *instance;
    }

    inline std::uint64_t published_sequence(
        const Binding& binding, std::optional<std::uint64_t> generation) noexcept
    {
        try {
            return hints().sequence(binding, generation);
        } catch (...) {
            return 0;
        }
    }

    inline void discard_context(const void* context) noexcept
    {
        try {
            hints().discard_context(context);
        } catch (...) {
        }
    }
} // namespace ilemu::runtime_detail::lazy_shared_resident
