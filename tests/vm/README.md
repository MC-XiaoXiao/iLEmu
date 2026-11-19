# VM regressions

Run the radix index test independently:

```sh
c++ -std=c++20 -O2 -UNDEBUG -Isrc/foundation/include tests/vm/radix_page_table.cpp -o build/validation/radix-page-table
build/validation/radix-page-table
```

After building the product, run the fork, alias, JIT and checked-copy tests:

```sh
python3 tests/mach/run-transport.py build/validation/product-build build/validation tests/vm/radix_fork.cpp
python3 tests/mach/run-transport.py build/validation/product-build build/validation tests/vm/guest_copy_window.cpp
```

Fork assertions count actual byte-storage detachments and compare backing
pointers before any write. Copy tests cover page boundaries, partial faults,
read-only output, 32-bit wraparound, file faults, stat isolation, iovec import,
recvmsg header preservation and all three kevent wire formats. Run these
separately from firmware measurements.

To isolate index lookup cost from guest execution, gates, backing locks and JIT:

```sh
c++ -std=c++20 -O3 -DNDEBUG -Isrc/foundation/include tests/vm/radix_lookup_benchmark.cpp -o build/validation/radix-lookup-benchmark
build/validation/radix-lookup-benchmark
```

This diagnostic compares the baseline's map-owned pages plus two-level pointer
index against the current radix index. Each distribution has 65,536 resident
pages, shuffled hits/misses, and five timed samples; output is median ns/lookup.
It cannot attribute whole-boot CPU/JIT changes. Stop-time `perf-radix-layout`
reports unique live leaves and sparse occupancy; `perf-memory-writes` reports
byte COW detachments, metadata copies and actual JIT write-pointer clears.
Refresh clears can restore the same pointer; fork clears are a subset of refresh
clears. Bulk clears include teardown. These counts are not JIT recompilations.
