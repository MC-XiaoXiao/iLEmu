# Descriptor and kqueue regressions

After building the product, run the shared-fileglob lifetime and producer-driven
knote tests with assertions enabled:

```sh
python3 tests/mach/run-transport.py build/validation/product-build build/validation tests/kernel/file_table_kevent.cpp
```

The test covers independent fd flags, shared offsets and status flags through
dup/fork/transfers, final-reference ownership, fd reuse, EV_CLEAR, EV_DISPATCH,
EV_ONESHOT, EV_UDATA_SPECIFIC, bounded delivery, process/timer producers, nested
kqueues and cycle rejection. Run it separately from firmware measurements.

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
