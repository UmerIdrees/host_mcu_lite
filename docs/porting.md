# Porting guide

How to bring HML to a new target, and the constraints you will hit. Written for
an engineer who has the source and an MCU toolchain, and wants T0 frames flowing.

**Read [limitations.md](limitations.md) first.** Note the memory difference
between an MCU sender (~1.8 KB Flash, no reassembler needed) and a receiver
(`hml_reasm_open(r, 0)` defaults to 2 MiB heap, whereas `hml_reasm_open_buffers()`
takes caller-supplied static buffers of any bounded frame size).

---

## 1. The one architectural rule

> **There must be NO `#ifdef` inside `src/core/`.**

This is stated in `include/hml/hml_port.h` and it is enforced by a test:
`test_core_no_ifdef` fails the build if a preprocessor conditional appears in
core. All portability lives in `ports/`.

This is a good rule and it is why the core is readable, so respect it. If you
find yourself wanting a `#ifdef` in `src/core/hml_reasm.c`, the answer is a new
port-level function, not a conditional.

**What is in `src/protocol` and `src/core`:** `src/protocol` holds `hml_crc`
and `hml_proto_frame` / `cfg`; `src/core` holds `hml_reasm`, `hml_stream`,
`hml_latency`, and the `hml_transport` registry. None of it touches an OS (and
`test_core_no_ifdef` scans all 30 `.c`/`.h` files under `src/`).

**What is a port:** `hml_clock_us`, the `hml_sock_*` UDP calls, and the build
rules. That's the whole contract.

---

## 2. The port contract

A port must supply exactly two things: a clock, and the `hml_sock_*` family.
The same six symbols are declared in one place, the `HML_PORT_FN_LIST`
X-macro in `include/hml/hml_partition.h`, and `cmake/hml_firmware.cmake`
generates a translation unit from it whose initialisers are real function
addresses. Adding that file to your port's sources turns a missing symbol into a
link error that names it:

```cmake
add_library(my_port STATIC src/port_my_board.c ${hml_firmware_contract_source})
target_link_libraries(my_firmware PRIVATE my_port hml::hml_core)
```

Your port must **not** also define `hml_port_contract_check` itself; both
example stubs say so in a comment, because defining it in both places is a
duplicate symbol. Note that the generated object is unreferenced data, so a
linker with `--gc-sections` may discard it — force it with
`-u hml_port_contract_check` if that happens. The full contract, including which
libc functions the portable arms call, is in
[final_partitioning.md](final_partitioning.md) section 3.

### 2.1 `uint64_t hml_clock_us(void)`

A monotonic microsecond counter. It is used for two unrelated purposes and
**you must not conflate them**:

1. **Timeouts** — beacon scheduling, request/response budgets, poll deadlines.
   A coarse or jumpy clock breaks control-plane timeouts.
2. **Latency samples** — `hml_clock_us() - ts_us` becomes a histogram sample.
   See §6; this one has a trap.

It does **not** need to be a wall clock and does not need to be synchronised to
anything. The three shipped ports each use their own monotonic source:
`CLOCK_MONOTONIC` on POSIX, `esp_timer_get_time` on ESP-IDF, FreeRTOS ticks
converted on FreeRTOS/lwIP.

```c
/* src/core calls this; never inline a different one in core. */
uint64_t hml_clock_us(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}
```

### 2.2 The `hml_sock_*` calls

From `include/hml/hml_sock.h` — five functions, IPv4 only in v1:

| Function | Contract | Notes |
| --- | --- | --- |
| `hml_sock_udp_create(out, bind_ip, bind_port, broadcast)` | Create a UDP socket; bind when `bind_port != 0`; set `SO_BROADCAST` when `broadcast`. `bind_ip` is a host-order IPv4 (`HML_IP_ANY` = 0.0.0.0, `HML_IP_LOOPBACK` = 127.0.0.1) | must be **non-blocking**; every shipped port sets `O_NONBLOCK` |
| `hml_sock_set_dest(s, ip, port)` | Set the default destination | `ip` is host-order |
| `hml_sock_send(s, buf, n)` | Send one datagram | `HML_ERR_AGAIN` on would-block, `HML_ERR_IO` on a short/failed send |
| `hml_sock_recv(s, buf, cap, n, timeout_ms)` | Receive one datagram | `timeout_ms < 0` block, `0` poll, `> 0` bounded wait; returns `HML_OK` with `n > 0`, `HML_ERR_AGAIN` for poll/timeout, or `HML_ERR_IO` |
| `hml_sock_close(s)` | Close | |

**The return-code mapping is not cosmetic.** The send path's
retry-safety guarantee depends on it: when `hml_sock_send` returns non-`HML_OK`,
`hml_stream_send_frag` deliberately does **not** advance `next_seq` / `frag_idx`
/ `frame_bytes`, and `roce_emit` does **not** advance `psn` / `ip_id`. A port that
returns `HML_OK` for a datagram that was not sent will cause sequence corruption.
A port that swallows a would-block into `HML_OK` will silently drop data with
no counter. Map errors honestly.

**`timeout_ms` is advisory, not exact.** The control server computes poll
deadlines from it and tolerates early returns. Returning early with
`HML_ERR_AGAIN` is safe; returning *late* is not.

### 2.3 Two extra obligations, not spelled out in the header

These are not in `hml_sock.h` but the code depends on them, and getting them
wrong is the most common way to port this badly:

* **A bounded receive queue (raw lwIP ports).** lwIP's raw UDP callback runs on
  the tcpip thread and must not block. `ports/freertos_lwip` hands off to a
  configurable FreeRTOS queue (`HML_PORT_FREERTOS_RXQ_LEN`, default 8 items),
  **drops with `pbuf_free` when full**, and counts overflows explicitly via
  `hml_port_freertos_sock_rx_drops()` and `hml_port_freertos_total_rx_drops()`
  (see [backpressure.md](backpressure.md) §2.4). Size `HML_PORT_FREERTOS_RXQ_LEN`
  deliberately; 8 is a starting point, not a recommendation. All `pbuf` and
  drop-counter operations synchronize under `LOCK_TCPIP_CORE`.
  (`ports/esp_idf` uses thread-safe `lwip/sockets.h` BSD sockets instead of raw
  PCBs, and `ports/posix` relies on the kernel UDP receive buffer.)
* **`SO_RCVBUF` sizing.** `ports/posix/hml_port_posix.c` now requests a 2 MiB
  receive buffer (best-effort; kernel clamps to `net.core.rmem_max`). On MCU
  ports, configure lwIP's mailbox/receive buffers explicitly (`CONFIG_LWIP_SO_RCVBUF`
  / `CONFIG_LWIP_TCPIP_RECVMBOX_SIZE`) to avoid silent drops under bursts.

---

## 3. Platform detection

`include/hml/hml_port.h` picks a tag in this order:

```c
#if defined(HML_NO_POSIX) && defined(HML_PORT_POSIX)
#  error "HML_NO_POSIX and HML_PORT_POSIX are mutually exclusive..."
#endif

#if defined(HML_PORT_POSIX)
#elif defined(HML_NO_POSIX)
/* embedded/RTOS: no automatic POSIX tag, no automatic FreeRTOS tag either */
#elif defined(__linux__) || defined(__APPLE__) || defined(__unix__)
#define HML_PORT_POSIX
#elif defined(HML_PORT_FREERTOS)
#elif defined(FREERTOS) || defined(ESP32) || defined(ESP_PLATFORM)
#define HML_PORT_FREERTOS
#endif
```

A port may predefine `-DHML_NO_POSIX=1` (and optionally its own tag) or rely on
the compiler macros. **Passing `-DHML_NO_POSIX=1` is essential on a cross-compile
from Linux**, because otherwise `__linux__` matches before `HML_PORT_FREERTOS`
and tags the build as `HML_PORT_POSIX`.

Note the tag is `HML_PORT_FREERTOS` for **both** MCU ports — ESP-IDF is built on
FreeRTOS, so the two share a tag and differ by build rules, not by tag.

---

## 4. The three shipped ports

| Port | Directory | Tag | Status |
| --- | --- | --- | --- |
| POSIX host | `ports/posix` | `HML_PORT_POSIX` | **fully built and tested** on Linux |
| FreeRTOS/lwIP | `ports/freertos_lwip` | `HML_PORT_FREERTOS` | **real path cross-compiled (`arm-none-eabi-gcc -Os -Werror`, 844 B Flash, 16 B `.bss`); not yet run on physical silicon** |
| ESP-IDF | `ports/esp_idf` | `HML_PORT_FREERTOS` | **real BSD lwIP + `esp_timer` path cross-compiled (`-Os -Werror`, 756 B Flash) + `examples/esp32_sender/`; not yet run on physical silicon** |

**The honest caveat:** only the POSIX port has been executed end-to-end on real
sockets here. The real paths of `ports/freertos_lwip` and `ports/esp_idf` are
verified to cross-compile cleanly with `-Werror` under `arm-none-eabi-gcc` via
`tests/m5_ports/check_mcu_ports_compile.sh` (run in CI), while the Linux host
CMake build compiles their stub paths. Neither MCU port has been benchmarked on
physical hardware yet. See §7.

Installed target: only `hml::hml_port_posix` is exported by `install.cmake` — an
MCU port is a static library you link into your firmware image, not something
you `find_package`. See [install.md](install.md).

---

## 5. Adding a port: steps

1. **Create `ports/<name>/`** with a `CMakeLists.txt` producing a static library
   `hml_port_<name>`.
2. **Implement the six functions** from §2. Start by copying
   `ports/posix/hml_port_posix.c` — it is the smallest complete implementation
   and the only one that is tested.
3. **Add the tag** to `hml_port.h` if it is a new platform family, and make sure
   the branch order cannot be captured by `__linux__` on your build host.
4. **Wire it into the top-level `CMakeLists.txt`** alongside the other
   `add_subdirectory(ports/...)` calls.
5. **Do not add `#ifdef` to `src/core`.** If you need a new capability, add a
   function to the port and declare it in `include/hml/`.
6. **Port the clock first and test it.** Write a test that samples
   `hml_clock_us()` in a loop and asserts it is non-decreasing and roughly the
   right rate. A bad clock silently breaks every timeout in the control plane
   and poisons the latency histogram.
7. **Test the socket layer** with a loopback send/receive, including the
   `HML_ERR_AGAIN`-on-would-block mapping. Do this before touching the data
   plane; the sequence guarantees in §2.2 are untestable otherwise.
8. **Then run T0.** Use the quickstart in the [README](../README.md) against
   your target.

### 5.1 Build-rule shape

Follow `ports/posix/CMakeLists.txt`. The important properties:

* The port library is **static** and links `hml_core` (or is linked alongside
  it); the installed export is `hml::hml_port_posix`.
* On MCU ports, keep the real path behind a guard and provide a **host-buildable
  stub** so the tree still configures and tests on a Linux CI box. This is what
  the two existing MCU ports do.
* Guard the whole directory with the same `HML_BUILD_TESTS` / option pattern
  the other ports use, so a cross-build does not try to build host tools.

---

## 6. The clock-domain trap (read before trusting latency)

The latency tap is one line in `src/core/hml_reasm.c:177`:

```c
uint64_t now = hml_clock_us();
if (s->final_hdr.ts_us == 0u || now < s->final_hdr.ts_us) {
  r->lat.skew_samples++;
} else {
  (void)hml_latency_record(&r->lat, now - s->final_hdr.ts_us);
}
```

The sender stamps `ts_us` with **its own** `hml_clock_us()`; the receiver
subtracts it from **its own**. There is no PTP, no NTP, no sync of any kind.

Therefore:

* **Loopback on one board:** both ends read the same counter, so the delta is
  real. This is the only configuration where the numbers mean anything.
* **Two boards, unsynchronised:** the delta is dominated by the clock offset.
  You will get a plausible-looking number that is simply wrong.
* **MCU to host:** same problem, and worse, since the clocks have different
  epochs.

The code does the honest thing when it detects this — an unstamped or
backwards-timestamped frame is counted in `skew_samples` and **excluded** from
the histogram rather than clamped into it — and `hml_host` refuses to print
`PASS`/`FAIL` unless `skew_samples == 0`. So a misconfigured deployment shows
`verdict=TBD` rather than a fake green.

**If you need real two-ended latency, you must add time sync yourself** and
either re-stamp before recording or subtract a measured offset. Out of scope
here. Also note `p99` currently equals `max` in practice, because the 64-bucket
histogram's tail is unresolved — see [backpressure.md](backpressure.md) §4.

---

## 7. The MCU reality check

Before you start, confirm which profile your target needs:

* **MCU sender-only profile** (typical sensor node, e.g. `examples/esp32_sender/`):
  does **not** link `hml_reasm.c` at all. Measured ARM Cortex-M4 (`-Os`) Flash
  footprint is **1,780 B** (`crc` + `protocol` + `stream` + `transport` + `udp`)
  plus **628–708 B** for the ESP-IDF/FreeRTOS port, with **32 B `.bss`** and a
  single 1,458-byte datagram buffer.
* **MCU receiver / reassembler**:
  * **`hml_reasm_open(r, 0)`** allocates **`2 * HML_MAX_FRAME_SIZE` = 2 MiB of
    heap** initially (gather plus 1 inline slot) and lazily allocates private
    per-stream staging buffers up to `max_slots` (default 8, configurable via
    `hml_reasm_open_ex()`). Do **not** pass `0` on a small MCU.
  * **`hml_reasm_open_buffers(out, ctx_mem, ctx_mem_size, staging_buf, gather_buf, capacity)`**
    provides a **zero-heap, caller-supplied static-buffer** reassembly API (use
    `hml_reasm_ctx_size()` to size `ctx_mem`). See `examples/hello/hello_hml.c`
    for a complete working example.
  * Remember that `capacity` is a hard frame-size ceiling: any frame larger than
    `capacity` is poisoned and dropped whole (`frames_dropped++`). Pair it with
    `hml_stream_cfg.max_frame_bytes` at the sender.

Also budget for:

* The **8-deep** FreeRTOS/lwIP raw-PCB receive queue (~11 KiB of datagrams),
  whose overflow is unaccounted — it shows up only as reassembly `gaps`. (The
  ESP-IDF port uses thread-safe `lwip/sockets.h` BSD sockets instead of raw PCBs.)
* ESP-IDF / lwIP **config knobs** in `examples/esp32_sender/sdkconfig.defaults`
  (e.g. `CONFIG_LWIP_SO_RCVBUF=y`, `CONFIG_ESP_MAIN_TASK_STACK_SIZE=6144`).
* **Task stack depth.** No measured silicon figures exist for any port. Measure
  `hml_control_poll` and the sender/demux loop on your target board.

The honest summary: the embedded core and real MCU port paths now cross-compile
cleanly with `arm-none-eabi-gcc -Os -Werror` (`tests/m5_ports/check_mcu_ports_compile.sh`)
and have a zero-heap static-buffer reassembly API, **but neither MCU port has
been flashed or benchmarked on physical hardware yet.** Plan for hardware
bring-up and stack/buffer tuning on your board.

---

## 8. Checklist for a new port

- [ ] `hml_clock_us` non-decreasing, correct rate
- [ ] all five `hml_sock_*` functions implemented, honest error mapping
- [ ] non-blocking sends; `HML_ERR_AGAIN` on would-block, **never** `HML_OK`
- [ ] `hml_sock_recv` honours `timeout_ms < 0 / 0 / > 0`
- [ ] `SO_RCVBUF` sized deliberately
- [ ] bounded RX queue sized deliberately, with an overflow counter
- [ ] no `#ifdef` added to `src/core` (`test_core_no_ifdef` enforces it)
- [ ] builds under the **real** target toolchain, not just the host stub
- [ ] T0 quickstart passes on the target: `hml_gen` -> `hml_host`, hashes match
- [ ] reassembly memory fits the target's heap (see §7)
- [ ] stack depth for `hml_control_poll` measured
- [ ] documented: FreeRTOS/lwIP config knobs, any clock caveat

---

## See also

* [limitations.md](limitations.md) — non-goals and the MCU blockers.
* [backpressure.md](backpressure.md) — overflow policy, the RX queue, latency.
* [public_api.md](public_api.md) — the full port-facing API.
* [install.md](install.md) — how the POSIX port is installed and consumed.
* [final_partitioning.md](final_partitioning.md) — the component split, and the link-time port contract.
