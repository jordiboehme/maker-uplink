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

## The host box and the client

`uplink-box` (`core/host/uplink_box.cpp`) is the core behind a small POSIX TCP server. It has a file `Store`, heap slots, the `test` driver and libsodium random numbers. It is built with the tests (`build/core/uplink-box`).

```
uplink-box --port 0 --state-dir <dir> --speed 20000000 --name <name>
```

- `--port` is 6060 by default. 0 picks a free port.
- `--speed` is the speed of the test machine in bytes per second (200000 by default).
- The first line on stdout is `listening <port>`.
- Commands on stdin, one per line: `p` short press, `l` long press, `w` wipe press, `u` unplug the machine, `c` plug it in, `h` print `accepted <bytes> <sha256>`, `s` print the state name, `q` quit.
- `kill -9` and a start with the same `--state-dir` model a power loss. The state file is written to a temp file and renamed, so it is never half written.

`client/tests/against_core.rs` runs the Rust client against it. Set `UPLINK_BOX_BIN` to the binary, or the tests skip themselves:

```
UPLINK_BOX_BIN=$PWD/build/core/uplink-box cargo test --test against_core   # in client/
```

## Handoff to plan 3 (the ESPHome hub)

- **Hub:** the hub compiles `uplink_*.cpp` from the component folder. It brings noise-c and libsodium itself, with ESPHome's versions (`NOISE_C_VERSION` 0.1.31, libsodium 1.10021.12), plus mlkem-native, miniz and ArduinoJson. It must not assume ESPHome's `noise` component is loaded.
- **Threads:** one uplink task calls `Core`. The USB task feeds the plotter behind `Driver::offer`. Entities read `snapshot()`.
- **ML-KEM:** encapsulation stack use on Xtensa is unknown. Measure it in plan 3 and run pairing on a task with enough stack.
- **lwIP:** the TCP receive window is at most 64 KiB (protocol.md Keepalive).
- **Sockets:** the core caps connections at 4 only once their intro is accepted. A connection that has not sent its intro yet is not capped by the core (it is closed after 30 s). The hub caps the sockets it accepts, so many silent sockets cannot use up the memory.
- **Store:** `Persisted` has no serialized form in the core. The NVS `Store` must store every field: the keys, the hold, and the run with its `size` and `chunks` (or default them on load) and the reset mark fields. A missing or damaged record loads as empty. The host box's file store (`uplink_box.cpp`) is a model. Plan 3 also writes with wear in mind. The core saves only when the stored state changes.
- **Memory during a run:** allocations on the box should be nothrow and done once (the `ChunkReader` and its command buffer), so that a low heap fails the run with `box_error` and does not abort. This is still open.
- **Still open for plan 3:** the `Store` on NVS with wear in mind; `Press` timing (5 s, 15 s) from GPIO0; the real updater behind the `update` gate.

## Licence

The core is GPL-3.0, like the rest of the firmware. The dependencies are permissive: ArduinoJson (MIT), ESPHome's libsodium port (ISC and MIT), ESPHome's noise-c (MIT), mlkem-native (Apache-2.0 OR ISC OR MIT) and doctest (MIT, tests only).
