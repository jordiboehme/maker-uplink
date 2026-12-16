# Uplink core

The core is the protocol of the box as plain C++. It has no ESPHome code, no Arduino and no ESP-IDF. It runs on a computer, so it is tested there against the vectors in `docs/vectors/`.

The sources are the files `components/maker_uplink/uplink_*.{h,cpp}`. They sit flat in the component folder because ESPHome compiles only the files directly in an external component's folder. This folder (`core/`) holds the host build and the tests.

## The one-thread contract

The core is sans-IO and single-threaded. It takes bytes per connection, button presses, machine events and the time. It gives back bytes per connection and bytes for the driver.

- Every call into the core comes from one thread.
- The time is always an argument (`now_ms`). The core never sleeps and never reads a clock.
- Randomness, storage, slot memory and the driver are injected (`uplink_ports.h`).

`core/tests/design_rules.cpp` checks that the core sources never include ESPHome or Arduino headers.

## Build and test

You need CMake 3.24 or newer and Ninja. The dependencies are downloaded by CMake and checked by SHA-256 (`cmake/deps.cmake`).

```
cmake -S core -B build/core -G Ninja -DCMAKE_BUILD_TYPE=Debug -DUPLINK_SANITIZE=ON
cmake --build build/core
ctest --test-dir build/core --output-on-failure
```

`UPLINK_SANITIZE=ON` adds AddressSanitizer and UndefinedBehaviorSanitizer. Use `-DCMAKE_BUILD_TYPE=Release` without it for the plain build.

The suites `session`, `hold`, `hostile`, `pairing`, `run` and `persist` are ctest entries of their own, so `ctest -R hold` runs only that suite. `uplink_core_tests` runs the rest. `core/tests/harness.h` has a box on a test clock and in-memory apps that do the intro, the handshake and requests like a real app. `core/tests/runs.h` cuts test runs into chunks and sends them.

## Licence

The core is GPL-3.0, like the rest of the firmware. The dependencies are permissive: ArduinoJson (MIT), ESPHome's libsodium port (ISC and MIT), ESPHome's noise-c (MIT), mlkem-native (Apache-2.0 OR ISC OR MIT) and doctest (MIT, tests only).
