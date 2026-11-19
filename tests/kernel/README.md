# Descriptor and kqueue regressions

After building the product, run the shared-fileglob lifetime and producer-driven
knote tests with assertions enabled:

```sh
python3 tests/mach/run-transport.py build/validation/product-build build/validation tests/kernel/file_table_kevent.cpp
```

The test covers independent fd flags, shared offsets and status flags through
dup/fork/transfers, final-reference ownership, fd reuse, EV_CLEAR, EV_DISPATCH,
EV_ONESHOT, EV_UDATA_SPECIFIC, bounded delivery, socket/pipe/vnode/proc/timer/Mach
producers, fileport/kernel-send/imported-fd lifetimes, nested kqueues and cycle rejection. Run it separately from firmware measurements.

The syscall-level multiplex and pthread workqueue regressions use the same runner:

```sh
python3 tests/mach/run-transport.py build/validation/product-build build/validation tests/kernel/multiplex_waits.cpp
python3 tests/mach/run-transport.py build/validation/product-build build/validation tests/kernel/workqueue_events.cpp
```

The copy-window fault regression checks successful-prefix event consumption,
receipt stopping, and IOKit scalar/structure ordering and copyout faults:

```sh
python3 tests/mach/run-transport.py build/validation/product-build build/validation tests/kernel/kevent_copy_fault.cpp
```

## Complete V2 regression set (nine groups)

Use one Release/IPO product throughout. From the repository root:

```sh
cmake -S . -B build/validation/product-build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DILEMU_ENABLE_IPO=ON \
  -DCMAKE_EXE_LINKER_FLAGS=-flto=2 \
  -DILEMU_WORKSPACE_DIR=/home/xxiao/Projects/Project_iLEmu
cmake --build build/validation/product-build --target ilemu -j 8
```

| Group | Command |
| --- | --- |
| 1. Mach namespace/routes/mqueue/ports | `tests/mach/run.sh build/validation` |
| 2. Mach receive transport | `python3 tests/mach/run-transport.py build/validation/product-build build/validation` |
| 3. FileTable / kqueue sources and fileport lifetime | `python3 tests/mach/run-transport.py build/validation/product-build build/validation tests/kernel/file_table_kevent.cpp` |
| 4. Multiplex / target abort | `python3 tests/mach/run-transport.py build/validation/product-build build/validation tests/kernel/multiplex_waits.cpp` |
| 5. Workqueue events | `python3 tests/mach/run-transport.py build/validation/product-build build/validation tests/kernel/workqueue_events.cpp` |
| 6. Kevent copy faults | `python3 tests/mach/run-transport.py build/validation/product-build build/validation tests/kernel/kevent_copy_fault.cpp` |
| 7. Radix index | `c++ -std=c++20 -O2 -UNDEBUG -Isrc/foundation/include tests/vm/radix_page_table.cpp -o build/validation/radix-page-table && build/validation/radix-page-table` |
| 8. Fork / COW / JIT | `python3 tests/mach/run-transport.py build/validation/product-build build/validation tests/vm/radix_fork.cpp` |
| 9. GuestCopyWindow | `python3 tests/mach/run-transport.py build/validation/product-build build/validation tests/vm/guest_copy_window.cpp` |

Every command must exit **0**. Successful assertion binaries may print nothing;
compiler warnings are not test results. The runners force assertions on with
`-UNDEBUG` even for Release libraries and link the selected product's libraries.
Group 1 contains four unit binaries. Run builds/regressions before firmware
measurements, with no concurrent emulator. Firmware acceptance requires fresh
rootfs copies, 120-second runs, exit 0, at least 151 distinct check-in requests,
and matching fork/vfork plus exact service sets for performance comparisons.
