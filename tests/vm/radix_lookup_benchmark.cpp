// SPDX-License-Identifier: MPL-2.0
// Isolates resident-page index lookup; excludes gates, backing bytes and JIT.
// Baseline shape matches 8ea9aa8's PageMap + PageLookupChunk ownership.
#include "foundation/radix_page_table.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <map>
#include <memory>
#include <random>
#include <vector>
struct Page { std::array<std::uint64_t, 6> data {}; };
struct Copy { void operator()(Page&, bool) const {} };
struct Baseline {
    std::map<std::uint32_t, Page> pages;
    std::array<std::unique_ptr<std::array<Page*, 1024>>, 1024> roots {};
    void add(std::uint32_t address) {
        auto& page = pages[address];
        auto& root = roots[address >> 22];
        if (!root) root = std::make_unique<std::array<Page*, 1024>>();
        (*root)[(address >> 12) & 1023] = &page;
    }
    const Page* find(std::uint32_t address) const {
        const auto& root = roots[address >> 22];
        return root ? (*root)[(address >> 12) & 1023] : nullptr;
    }
};
using Radix = ilemu::RadixPageTable<Page, Copy>;
volatile std::uint64_t sink;
template<class Table> double measure(const Table& table, const std::vector<std::uint32_t>& queries) {
    std::vector<double> samples;
    for (int round = 0; round < 5; ++round) {
        std::uint64_t hits {};
        const auto start = std::chrono::steady_clock::now();
        for (int repeat = 0; repeat < 32; ++repeat)
            for (const auto address : queries) {
                const auto* page = table.find(address);
                hits += page ? 1U + page->data[0] : 0U;
            }
        const auto end = std::chrono::steady_clock::now(); sink = hits;
        samples.push_back(std::chrono::duration<double,std::nano>(end-start).count() /
            (32.0 * queries.size()));
    }
    std::sort(samples.begin(), samples.end()); return samples[2];
}
int main() {
    for (const bool sparse : {false, true}) {
        Baseline baseline; Radix radix; std::vector<std::uint32_t> queries;
        for (std::uint32_t i = 0; i < 65536; ++i) {
            const auto address = sparse ? ((i % 1024) << 22) + ((i / 1024) << 12) : i << 12;
            baseline.add(address); radix.try_emplace(address);
            queries.push_back(address); queries.push_back(address + (sparse ? 0x200000U : 0x40000000U));
        }
        std::mt19937 random {42}; std::shuffle(queries.begin(), queries.end(), random);
        const auto old = measure(baseline, queries), current = measure(radix, queries);
        std::cout << (sparse ? "sparse" : "dense") << " baseline-ns=" << old
            << " radix-ns=" << current << " ratio=" << current/old << '\n';
    }
}
