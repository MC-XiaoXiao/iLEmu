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
