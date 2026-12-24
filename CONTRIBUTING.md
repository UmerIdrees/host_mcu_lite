# Contributing to Host MCU Lite (`hml`)

Contributions are welcome — especially hardware benchmarks on physical MCUs or ConnectX NICs, new RTOS/MCU ports, parser fuzzing cases, and Python/Holoscan integration improvements.

## Engineering Rules (Enforced in CI)

1. **Zero `#ifdef` in `src/core/`:** Platform conditionals belong strictly in `ports/` or CMake backend selection. `test_core_no_ifdef` fails the build on violations.
2. **Strict C11 & zero warnings:** Every PR must build cleanly with `-DHML_WARNINGS_AS_ERRORS=ON` (`-Wall -Wextra -Wpedantic -Wshadow -Werror`).
3. **Fail-closed parsers:** Reject bad magic, unknown version, non-zero reserved bytes, truncation, trailing junk, and bad CRCs before mutating state.
4. **ASan + UBSan clean:** All non-Renode tests must pass under `-fsanitize=address,undefined` with zero leaks or UB.
5. **Honest evidence:** Never claim hardware throughput, latency, or silicon compatibility without a reproducible command and measured output.

## Local Verification Checklist

```sh
# 1. Release build with warnings-as-errors + full CTest suite
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DHML_WARNINGS_AS_ERRORS=ON
cmake --build build -j$(nproc)
ctest --test-dir build --output-on-failure

# 2. Memory safety (ASan + UBSan)
cmake -S . -B build_asan -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer"
cmake --build build_asan -j$(nproc)
ctest --test-dir build_asan --output-on-failure -E "renode"

# 3. Python DLPack bridge self-test
python3 examples/holoscan_operator/hml_dlpack_receiver.py --selftest

# 4. ARM Cortex-M4 cross-compile & footprint check (requires gcc-arm-none-eabi)
bash tests/m5_ports/check_mcu_ports_compile.sh
```

## Submitting a Pull Request

- Keep PRs focused and include unit tests (and fuzz corpus entries for wire-format changes).
- Update relevant documentation under `docs/` if public headers, wire bytes, or verified capabilities change.
- By contributing, you agree that your contributions are licensed under the MIT License (`LICENSE`).
