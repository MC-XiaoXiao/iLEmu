# Mach IPC regression tests

Run namespace generation/aliasing, MIG routing and receive-wait ownership tests:

```sh
tests/mach/run.sh build/validation
```

After building the product, exercise queued receive, MACH_RCV_LARGE and rights
ownership when body copyout fails:

```sh
python3 tests/mach/run-transport.py build/validation/product-build build/validation
```

The transport harness uses the product's compilation and link settings and
assertions enabled. Run it separately from firmware performance measurements.
