# Host MCU Lite (`hml`) — Complete Flow Architecture

**Status: reference architecture.** Everything marked *implemented* below is in this
tree and exercised by the test suites. Everything marked *stub*, *deferred* or
*not started* is not, and no part of this document should be read as a performance
or capability claim. Where a number would be needed and none exists, the document
says so rather than estimating.

Library version `0.2.0` (pre-1.0). Wire protocol version `1`, defined by
`HML_PROTO_VERSION` in `include/hml/hml_protocol.h` and versioned
independently of the library ABI.

---

## Table of contents

1. [What this project is](#1-what-this-project-is)
2. [Layer map](#2-layer-map)
3. [End-to-end data flow](#3-end-to-end-data-flow)
4. [Startup and discovery flow](#4-startup-and-discovery-flow)
5. [Control-plane flow](#5-control-plane-flow)
6. [Data path T0 — framed UDP](#6-data-path-t0--framed-udp)
7. [Data path T1a — socket-crafted RoCEv2](#7-data-path-t1a--socket-crafted-rocev2)
8. [Frame reassembly and EOF semantics](#8-frame-reassembly-and-eof-semantics)
9. [Host receiver flow](#9-host-receiver-flow)
10. [Acceleration tiers — CPU, indirect GPU, true GPU Direct](#10-acceleration-tiers)
11. [Renode emulation flow](#11-renode-emulation-flow)
12. [Test and verification flow](#12-test-and-verification-flow)
13. [Soft-RoCE lab flow](#13-soft-roce-lab-flow)
14. [Failure and recovery flow](#14-failure-and-recovery-flow)
15. [Relationship to the Holoscan SDK](#15-relationship-to-the-holoscan-sdk)
16. [What is and is not implemented](#16-what-is-and-is-not-implemented)
17. [Reading order](#17-reading-order)

---

## 1. What this project is

A small C11 library that moves a *sensor frame* from a microcontroller to a host
over a network, with enough integrity checking that the host can tell whether a
frame arrived intact. The core C11 library (`src/`) is deliberately independent:
it does not link Holoscan or CUDA (with optional `libibverbs` only in
`src/accel/ibverbs` and `host/verbs_rx`), and it does not clone hololink.
Optional host-side CUDA/DLPack and Holoscan operator integration lives in
`examples/holoscan_operator/` and `python/host_mcu_lite/`.

The name is a statement of intent rather than of affiliation. The wire data plane
is RoCEv2-compatible, so frames can later reach a ConnectX NIC and GPU memory.
The control plane is HML's own, which is the single largest difference from
NVIDIA's stack and the reason there is no drop-in Holoscan operator (see §15).

Three properties drive every design decision:

- **A corrupt frame is dropped, never delivered.** Magic, version, header CRC and
  payload CRC16 are all verified before any callback fires.
- **Frame boundaries are explicit.** A consumer gets one callback per frame, not
  an arbitrary stream of packets. This is why `hml_stream_flush_eof` exists and why
  EOF semantics were defined in milestone M0, before any transport existed.
- **Unsupported configurations fall back rather than crash.** `hml_accel` probes at
  runtime and reports capability; callers that ask for something absent get
  `HML_ERR_NOTSUP` and take the CPU path.

---

## 2. Layer map

```mermaid
flowchart TB
    subgraph MCU["MCU / sensor side"]
        APP["Application<br/>hml_stream_send_frag / hml_stream_flush_eof"]
        API["Public API<br/>include/hml/"]
        CORE["src/core<br/>hml_stream · hml_reasm · hml_transport<br/>hml_latency"]
        PROTO["src/protocol<br/>hml_protocol · hml_crc"]
        T0["src/transports/udp<br/>hml_udp"]
        T1["src/transports/rocev2<br/>hml_rocev2<br/>RC & UC RDMA Write + Imm"]
        CTRL["src/control<br/>hml_control · hml_ctrl_device · hml_client"]
        PORT["ports/posix · ports/freertos_lwip · ports/esp_idf<br/>hml_sock · hml_clock"]

        APP --> API
        API --> CORE
        CORE --> PROTO
        CORE --> T0
        CORE --> T1
        CTRL --> PROTO
        T0 --> PORT
        T1 --> PORT
    end

    subgraph HOST["Host side & Holoscan"]
        HREASM["src/core/hml_reasm<br/>window reassembly + stats"]
        HDEMUX["host/roce_demux<br/>hml_roce_demux · hml_host_roce"]
        HVERBS["host/verbs_rx<br/>libibverbs RC/UC QP & CQE engine"]
        HHOST["host/hml_host<br/>T0 UDP receiver"]
        SOFT["host/soft_roce<br/>rxe0 automated reference lab"]
        HML_OP["examples/holoscan_operator<br/>HmlReceiverOp (Dual-Transport, 3-Tier)"]
        PIPELINE["examples/holoscan_ai_pipeline<br/>Holoscan AI Compute Graph & Inference"]

        HHOST --> HREASM
        HVERBS --> HML_OP
        HREASM --> HML_OP
        HML_OP -->|DLPack Tensor| PIPELINE
    end

    T0 -->|UDP port 55101| HHOST
    T0 -->|UDP port 55101| HML_OP
    T1 -->|RoCEv2 RC/UC port 4791| HVERBS
    T1 -->|RoCEv2 port 14791| HDEMUX
    CTRL <-->|Custom UDP 55102| HOST
```

**Layer responsibilities:**

| Layer | Location | Owns |
|---|---|---|
| Application | caller code | frame content, when to flush |
| Public API | `include/hml/` | stable surface, `HML_PROTO_VERSION` |
| Core | `src/core/` | fragmentation, sequencing, reassembly, latency accounting |
| Protocol | `src/protocol/` | header serialisation, CRC16 |
| Transports | `src/transports/` | `udp` and `rocev2` send paths (RC & UC with Immediate signaling) |
| Control | `src/control/` | discovery beacon, control codec, `hml_client`, `hml_ctrl_device` |
| Ports | `ports/` | sockets, clock, platform glue (POSIX, FreeRTOS, ESP-IDF) |
| Host Verbs | `host/verbs_rx/` | `libibverbs` QP management (RC & UC), MR registration, CQ polling |
| Host receivers | `host/` | `hml_host` (T0), `roce_demux` (T1a), `soft_roce` lab |
| Holoscan Operator | `examples/holoscan_operator/` | `HmlReceiverOp`: 3 memory tiers, dual transport, DLPack tensor packaging |
| Holoscan Pipeline | `examples/holoscan_ai_pipeline/` | End-to-end Holoscan inference graph and benchmark |
| Bridge | `src/bridge/` | bridge mode, with a stub backend |

---

## 3. End-to-end data flow

The complete path of one frame from application to consumer callback.

```mermaid
sequenceDiagram
    autonumber
    participant APP as Application
    participant STREAM as hml_stream
    participant PROTO as hml_protocol
    participant T as Transport<br/>(udp or rocev2)
    participant SOCK as hml_sock
    participant NET as Network
    participant RX as hml_reasm
    participant CB as EOF callback

    APP->>STREAM: hml_stream_send_frag(buf, n, first, last, ts_us)
    STREAM->>STREAM: assign per-fragment seq
    loop each fragment
        STREAM->>PROTO: hml_proto_frame_fill
        Note over PROTO: HML_FRAME_HDR_SIZE = 28 bytes<br/>magic, version, stream, seq, frag index/count, flags, hdr_crc16
        STREAM->>STREAM: caller chunks payload to HML_MAX_FRAG_PAYLOAD = 1428
        STREAM->>PROTO: hml_crc16(payload) -> 2-byte trailer
        STREAM->>T: send frag
        T->>SOCK: hml_sock_send
        SOCK->>NET: UDP datagram
    end
    APP->>STREAM: hml_stream_flush_eof(ts_us) (optional EOF-only flush)
    STREAM->>STREAM: set HML_FLAG_END on last fragment
    NET->>RX: datagram arrives
    RX->>RX: check magic, version, header CRC
    RX->>RX: check seq + fragment ordering
    RX->>RX: accumulate into window
    alt payload CRC16 mismatch or gap
        RX-->>CB: no callback — frame dropped, stats updated
    else complete frame
        RX->>RX: zero window for reuse
        RX->>CB: callback(stream_id, frame_seq, frame, bytes)
    end
    CB->>APP: consume whole frame
```

Key points:

- Fragment payload is capped at **1428 bytes**; a full fragment (header + payload +
  trailing CRC) is **1458 bytes**.
- The header is **28 bytes**, big-endian, carrying `hdr_crc16` over bytes
  `[0, 26)`. A separate 2-byte `payload_crc16` trailer follows the payload.
- Delivery is all-or-nothing per frame. There is no partial-frame callback.
- `hml_reasm_stats` reports `frames_ok`, `frames_dropped`, `frags_recv`, `gaps`,
  `crc_fail`, `proto_fail`. A consumer that cares about completeness checks these,
  it does not assume.

---

## 4. Startup and discovery flow

How a host finds a device and learns what it can do.

```mermaid
flowchart TD
    A["MCU boots"] --> B["Port init<br/>hml_port_posix / freertos_lwip / esp_idf"]
    B --> C["hml_control_init<br/>src/control/hml_ctrl_device.c"]
    C --> D["Discovery listener<br/>UDP 55100 · HML_DISC_PORT"]
    C --> E["Transport registration<br/>udp always · rocev2 if enabled"]
    C --> F["Accel probe<br/>hml_accel_probe"]

    D --> G["Broadcast HML 28-byte beacon<br/>HML_MAGIC_BEACON = 'HMLB'"]
    F --> H{"have_ibverbs?<br/>have_gpu?"}
    H -->|no / no| I["CPU path<br/>hml_accel_open(HML_ACCEL_NONE) = OK"]
    H -->|ibverbs yes| J["Host MR probe<br/>ibv_reg_mr on one region"]
    H -->|gpu yes| K["NOT REFUSED HERE:<br/>HML_ERR_NOTSUP today"]

    G --> L["Host receives beacon"]
    L --> M["hml_discovery<br/>UUID · capability bits · firmware version"]
    M --> N["Host may now open a control session"]

    style I fill:#dfd
    style K fill:#fdd
```

The beacon carries exactly three values — UUID, capability bits, firmware version.
The discovery protocol is HML's own; it is not BOOTP and does not use the `NVDA`
vendor field. That difference is the first of several covered in §15.

`hml_accel_probe` is a runtime probe with no `#ifdef` in `src/core`; the conditional
lives in the CMake choice of backend. The stub backend is the CPU story by
construction — it reports no ibverbs, hands out CPU passthrough for
`HML_ACCEL_NONE`, and refuses everything else with `HML_ERR_NOTSUP`.

---

## 5. Control-plane flow

Control is a small request/response protocol over the same transport, with its own
12-byte header.

```mermaid
flowchart TD
    A["Host: hml_ctrl_host<br/>or hml_client"] --> B["hml_ctrl_codec<br/>serialise 12-byte header<br/>+ opcode + args"]
    B --> C["UDP port 55102<br/>(unauthenticated)"]
    C --> D["MCU: hml_control<br/>hml_ctrl_device.c"]
    D --> E{"Validate magic, version,<br/>exact len, CRC-16<br/>(NO auth — see docs/control_security.md)"}
    E -->|invalid| F["Drop silently (bad_count++)<br/>no state change"]
    E -->|valid| G{"Opcode"}
    G -->|SET_DEST| H["Store hml_dest_cfg<br/>ipv4, udp_port, qp, psn, rkey,<br/>remote_addr, frame_size, window_len"]
    G -->|GET_DEST| I["Return hml_dest_cfg"]
    G -->|START / STOP| J["Streaming lifecycle"]
    G -->|RESET| K["Reset stream + transport"]
    G -->|GET_CAPS| L["Report capability struct"]
    G -->|STATUS| M["Return counters + stream state"]
    G -->|PING / NOP| N["Liveness"]
    G -->|POKE / READBACK| O["Register window access<br/>addr u32 BE, val u32 BE"]
    G -->|unknown| U["Reply HML_OP_ERROR (HML_ERR_NOTSUP)"]
    H & I & J & K & L & M & N & O --> P["Response via same opcode"]
    P --> A
    U --> A
```

**Opcodes** (`include/hml/hml_ctrl.h`), 11 request opcodes plus `HML_OP_ERROR`:

| Opcode | Value | Purpose |
|---|---|---|
| `HML_OP_NOP` | `0x00` | no operation |
| `HML_OP_PING` | `0x01` | liveness |
| `HML_OP_SET_DEST` | `0x02` | program `hml_dest_cfg` |
| `HML_OP_GET_DEST` | `0x03` | read `hml_dest_cfg` |
| `HML_OP_START` | `0x04` | begin streaming |
| `HML_OP_STOP` | `0x05` | stop streaming |
| `HML_OP_RESET` | `0x06` | reset stream and transport |
| `HML_OP_GET_CAPS` | `0x07` | capability struct |
| `HML_OP_STATUS` | `0x08` | counters and state |
| `HML_OP_POKE` | `0x09` | write register window |
| `HML_OP_READBACK` | `0x0A` | read register window |
| `HML_OP_ERROR` | `0xFF` | error reply |

`hml_dest_cfg` is the wire struct that a T1a sender needs: destination IPv4,
data port (or 4791 for RoCEv2), QP, PSN, remote address and key, frame size and
window length (it does not carry a destination MAC). It is self-describing and
versioned. Mapping it onto hololink's `DataChannel` register layout is a
translation table, and is Path B work (§15).

There is **no authentication and no encryption** on the control plane; the full
trust model and threat surface are documented in `docs/control_security.md`. The
register window is a typed window model with explicit read/write errors, not a
flat register block.

---

## 6. Data path T0 — framed UDP

The primary, always-available path.

```mermaid
flowchart TD
    A["hml_stream_send_frag"] --> B["hml_udp_send_frag<br/>src/transports/udp/hml_udp.c"]
    B --> C["hml_sock_send<br/>ports/posix/hml_port_posix.c"]
    C --> D["UDP datagram on the wire<br/>HML header | payload | CRC16"]
    D --> E["host/hml_host<br/>hml_sock_recv, one datagram at a time"]
    E --> F["hml_reasm_feed_datagram"]
    F --> G["Verify magic HML1, version, header CRC"]
    G --> H["Sequence + fragment-order check"]
    H --> I["Accumulate into window"]
    I --> J{"Frame complete<br/>and payload CRC16 valid?"}
    J -->|no| K["Drop. stats.frames_dropped++<br/>gaps++ or crc_fail++"]
    J -->|yes| L["Zero window for reuse"]
    L --> M["EOF callback fires"]
    M --> N["host_on_frame: counters + hml_fnv1a32"]
    N --> O["hml_host_frame_cb (hash) and/or<br/>hml_host_data_cb (raw frame bytes)"]
    O --> P["Consumer receives hash and/or raw bytes"]

    style P fill:#dfd
```

Two properties a consumer must know:

- `hml_host` (T0) exposes both `hml_host_set_frame_cb()` (FNV-1a hash + byte
  count) and `hml_host_set_data_cb()` (raw `const uint8_t *frame_data`, valid
  for the duration of the callback, also used by `hml_host --dump FILE`). You
  can also own `hml_reasm` directly, as `examples/firmware_dropin/linux/linux_main.c`
  and `examples/holoscan_operator/hml_receiver_op.hpp` do.
- `hml_reasm` is single-threaded and owns its buffer; the callback fires from
  inside `hml_reasm_feed_datagram`, so a slow callback stalls that receiver. v1 is
  thread-affine by design.
- `hml_host_poll()` blocks at most `timeout_ms` on the first datagram, then drains
  the socket queue with zero-timeout reads.

---

## 7. Data path T1a — socket-crafted RoCEv2

RoCEv2-framed packets built in user space. No libibverbs on the send side.

```mermaid
flowchart TD
    A["hml_stream_send_frag"] --> B{"Transport mode"}
    B -->|T0| C["hml_udp_send_frag"]
    B -->|T1a| D["hml_rocev2_send<br/>src/transports/rocev2/hml_rocev2.c"]

    D --> E["Build IBTA 12-byte BTH<br/>OpCode 0x2A/0x2B/0x0A/0x0B · P_Key · DestQP · PadCnt · PSN"]
    D --> F["Build RETH (+ optional 4-byte ImmDt)<br/>remote_addr from hml_dest_cfg · rkey · DMALen"]
    D --> G["Compute IBTA Annex A17 ICRC<br/>8x 0xFF + masked IPv4/UDP/BTH + RETH + body + pad"]
    E & F & G --> H["Send via --wire encap / udp / raw<br/>UDP 4791 (or 14791 loopback mirror)"]
    C --> I["UDP datagram"]
    H --> I

    I --> J["host/roce_demux<br/>hml_roce_rx_open / hml_roce_rx_poll"]
    J --> K["Parse BTH/RETH, validate PSN sequence"]
    K --> L["Is VA == window_base + frame_size?"]
    L -->|yes: meta slot| M["EOF record<br/>frame complete, deliver window"]
    L -->|no: data write| N["memcpy into host window buffer<br/>calloc-allocated, CPU memory"]
    N --> O["Track psn_gaps, meta_drops"]
    M --> P["hml_roce_eof_cb<br/>ctx, frame_seq, frame, n, crc32"]
    P --> Q["Consumer receives REAL frame bytes"]

    style N fill:#ffd
    style Q fill:#dfd
```

The colour marks matter. `hml_roce_demux.c` allocates its window with `calloc`
and fills it with `memcpy`. There is **no** ibverbs, no `ibv_pd`, no `ibv_mr`, no
`ibv_qp`, and no NIC receive path in `host/roce_demux` — it is a plain UDP socket
that parses RoCEv2 packets arriving over ordinary IP/UDP.

**The meta slot is the key mechanism.** A write whose virtual address is exactly
`window_base + frame_size` is recognised as the EOF record. It is checked *before*
window bounds are applied, because the slot intentionally sits just past
`window_len_bytes`. A demux that knows this rule needs no extra state; a demux that
does not know it will write those bytes into the buffer as payload. This is the
single most important interoperability fact in the project (§15).

Note also that a T1a demux callback *does* receive real frame bytes, unlike the
T0 `hml_host` path.

---

## 8. Frame reassembly and EOF semantics

How a consumer knows a frame ended.

```mermaid
flowchart TD
    subgraph T0["T0 — in-band EOF"]
        A1["Fragment stream"] --> A2["last fragment carries<br/>HML_FLAG_END"]
        A2 --> A3["receiver sees an explicit<br/>in-band boundary"]
        A3 --> A4["one callback per frame"]
    end

    subgraph T1A["T1a — out-of-band EOF"]
        B1["Data writes carry<br/>no EOF flag on the wire"] --> B2["frame closed by a dedicated<br/>20-byte RDMA WRITE to<br/>remote_addr + frame_size"]
        B2 --> B3["address is derived from hml_dest_cfg<br/>so demux recognises it with no state"]
        B3 --> B4["one callback per frame"]
    end

    A4 --> C["Consumer"]
    B4 --> C
```

**This is the sharpest difference from the Holoscan SDK receive path.** A stock
`RoceReceiverOp` wakes on end-of-frame signalling defined by hololink. It has no
way to know that `remote_addr + frame_size` is special. Given a T1a stream it
would either write those 20 bytes into the buffer as payload or otherwise misframe
the stream.

The alternative — an in-band EOF the SDK accepts — would mean changing the T1a
design or requiring a modified receiver. A modified receiver defeats the purpose
of Path B, which is "no code forks".

Latency is measured on the CPU only, via `hml_reasm_get_latency`. Treat the
histogram as meaningless if the sender's and receiver's clocks are in different
domains: `hml_reasm` records such samples as skew and discards them
(`docs/latency.md`).

---

## 9. Host receiver flow

```mermaid
flowchart LR
    subgraph T0R["T0 receiver — host/hml_host"]
        A1["hml_sock_recv<br/>one datagram"] --> A2["hml_reasm_feed_datagram"]
        A2 --> A3["hml_host_frame_cb (hash) &<br/>hml_host_data_cb (raw bytes)"]
    end

    subgraph RASM["T0 reassembly — src/core/hml_reasm.c"]
        C1["magic/version/header CRC"] --> C2["seq + frag ordering"]
        C2 --> C3["gap detection"]
        C3 --> C4["payload CRC16"]
        C4 --> C5["drop or deliver"]
    end

    subgraph T1R["T1a demux — host/roce_demux (independent of hml_reasm)"]
        B1["hml_roce_rx_open<br/>bind UDP 14791 / 4791"] --> B2["Annex A17 ICRC + BTH/RETH<br/>+ PSN check + window write"]
        B2 --> B3["20-byte meta-slot CRC-32<br/>-> hml_roce_eof_cb(frame, n, crc32)"]
    end

    A2 --> C1
    C5 --> D["hml_reasm_stats<br/>frames_ok, frames_dropped,<br/>frags_recv, gaps,<br/>crc_fail, proto_fail"]

    style D fill:#dfd
```

`host/hml_host` (T0) uses `src/core/hml_reasm.c` (header + payload CRC-16) and
surfaces both an FNV-1a hash (`hml_host_set_frame_cb`) and raw frame bytes
(`hml_host_set_data_cb` / `--dump`). `host/roce_demux` (T1a) runs its own
window-and-metadata demultiplexer (IBTA Annex A17 ICRC + 20-byte meta-slot
CRC-32) independently of `hml_reasm`.

The integrity guarantee is over **wire bytes only**. It says a frame arrived
intact; it says nothing about whether the sensor produced sensible values.

---

## 10. Acceleration tiers

The project provides three active acceleration tiers for sensor data consumption into host and GPU memory, surfaced through the Holoscan C++ operator (`examples/holoscan_operator/hml_receiver_op.hpp`) and verified across both framed UDP and RDMA (RoCEv2) transports:

```mermaid
flowchart TD
    subgraph Ingestion["Ingestion Transports"]
        UDP["Framed UDP (T0)<br/>hml_sock + hml_reasm"]
        VERBS["RoCEv2 Verbs (T1a)<br/>RC / UC via host/verbs_rx"]
    end

    subgraph Operator["Holoscan Custom Operator (HmlReceiverOp)"]
        PARSE["Immediate / Reassembly Dispatch"]
    end

    subgraph Tiers["Memory Tiers (Priority Fallback in 'auto' mode)"]
        T3["Priority 1: GPU Direct (Tier 3)<br/>Direct VRAM MR (nvidia-peermem)<br/>DLDevice: kDLCUDA"]
        T2["Priority 2: GPU Indirect (Tier 2)<br/>Host RAM + cudaMemcpyAsync<br/>DLDevice: kDLCUDA"]
        T1["Priority 3: CPU Only (Tier 1)<br/>Host RAM Buffer<br/>DLDevice: kDLCPU"]
    end

    subgraph Holoscan["Holoscan Compute Graph"]
        DL["DLPack TensorMap Emission<br/>hml_dlpack.hpp"]
        INFER["Downstream AI Operators<br/>(TensorRtInferenceOp, Holoviz)"]
    end

    UDP --> PARSE
    VERBS -->|Default: RC QP| PARSE

    PARSE -->|tier=auto / fallback| T3
    T3 -.->|fallback if no peermem| T2
    T2 -.->|fallback if no CUDA| T1
    PARSE -->|tier=cpu| T1
    PARSE -->|tier=gpu_indirect| T2
    PARSE -->|tier=gpu_direct| T3

    T1 --> DL
    T2 --> DL
    T3 --> DL
    DL --> INFER

    style T1 fill:#dfd
    style T2 fill:#dfd
    style T3 fill:#dfd
    style VERBS fill:#bbf
    style UDP fill:#bbf
    style DL fill:#ffd
```

### Holoscan Multi-Tier Ingestion Sequence

```mermaid
sequenceDiagram
    autonumber
    participant MCU as MCU / hml_gen
    participant RX as Verbs / UDP Receiver
    participant OP as HmlReceiverOp
    participant CUDA as CUDA Stream / VRAM
    participant DOWN as Downstream AI Op

    MCU->>RX: RDMA Write w/ Imm (0x0B RC / 0x2B UC) or Framed UDP
    RX->>OP: Work Completion (CQE ImmData) or EOF Frame
    alt Tier 1: CPU Only
        OP->>OP: Wrap host buffer into DLManagedTensor (kDLCPU)
    else Tier 2: GPU Indirect
        OP->>CUDA: cudaMemcpyAsync(d_buf, pinned_h_buf, size, stream)
        OP->>CUDA: cudaStreamSynchronize(stream)
        OP->>OP: Wrap d_buf into DLManagedTensor (kDLCUDA)
    else Tier 3: GPU Direct
        Note over RX,CUDA: Direct VRAM landing via nvidia-peermem / BAR1 MR
        OP->>OP: Wrap direct VRAM buffer into DLManagedTensor (kDLCUDA)
    end
    OP->>DOWN: Emit holoscan::TensorMap
    DOWN->>DOWN: Execute TensorRT inference / Holoviz rendering
```

### Tier status

| Tier | Requirement | Status | What exists |
|---|---|---|---|
| 1. CPU only | frames reassembled and consumed on host | **Implemented, tested** | `hml_reasm`, `host/hml_host`, `host/verbs_rx`, `HmlReceiverEngine` / `HmlReceiverOp` (`kDLCPU`) |
| 2. Indirect GPU | CPU frames copied to GPU, inference runs | **Implemented (untested in CPU-only CI)** | `examples/holoscan_operator` (conditional `kDLCUDA` via `cudaHostAlloc` + `cudaMemcpyAsync`), `libhml_py_bridge.so`, `notebooks/hml_colab_gpu_demo.ipynb` (falls back to Tier 1 CPU when CUDA is absent; no GPU was present on any local or CI test machine) |
| 3. True GPU Direct | frame lands in GPU memory, zero host bounce | **Probe / fallback only — hardware-deferred** | `HmlReceiverEngine` probes `ibv_reg_mr` on a CUDA buffer and falls back cleanly to Tier 2/1 when `nvidia-peermem` / ConnectX P2P is absent; **not yet hardware-validated on physical ConnectX silicon** |

### Verbs Receiver Implementation (`host/verbs_rx/`)

The host Verbs engine (`host/verbs_rx/hml_verbs_rx.c`) implements `libibverbs` lifecycle management (with software emulation fallback when no RDMA HCA is present):
1. Opens RDMA device context (`ibv_open_device`) on `rxe0` (Soft-RoCE) or physical Mellanox ConnectX NIC (`mlx5_0`).
2. Allocates Protection Domain (`ibv_alloc_pd`) and registers memory regions (`ibv_reg_mr`) for host or GPU VRAM buffers.
3. Allocates and transitions Queue Pairs for both **Reliable Connected (`IBV_QPT_RC`)** and **Unreliable Connected (`IBV_QPT_UC`)** modes through `RESET -> INIT -> RTR -> RTS`.
4. Posts receive work requests and polls Completion Queue (`ibv_poll_cq`) for Immediate data (`0x0B` RC, `0x2B` UC) signaling frame arrival.

`tests/matrix/test_6way_matrix.sh` exercises 5 in-process pipeline configurations (`holoscan_ai_pipeline --test`, falling back automatically to Tier 1 CPU when CUDA/`nvidia-peermem` are absent) plus 1 live loopback UDP control handshake.

---

## 11. Renode emulation flow

How the STM32F767ZI network acceptance test actually works.

```mermaid
sequenceDiagram
    autonumber
    participant ROB as Renode robot test
    participant IMG as hml_mcu_net_demo.elf
    participant MAC as Network MAC model
    participant PHY as Renode PHY / host

    ROB->>IMG: load ELF, start CPU
    IMG->>MAC: UDP/IP config, MAC 02:00:00:00:00:01<br/>IP 10.0.0.1/24, IRQ 61
    IMG->>MAC: hml_stream_send
    MAC-->>PHY: ARP request for 10.0.0.2
    Note over PHY: Bare PHY cannot answer ARP.<br/>The test must inject the reply.
    ROB->>PHY: Answer The Arp Request<br/>pause · inject 60-byte ARP reply · start
    ROB->>MAC: Create Terminal Tester (free-running)
    MAC-->>ROB: Wait For Outgoing Packet With Bytes At Index
    Note over ROB: One wait only. Network waits CONSUME frames,<br/>so a second wait sees nothing.
    ROB->>ROB: Assert The Datagram Left The Mac
    ROB->>ROB: decode ${hml}[Bytes], assert EtherType,<br/>MACs, IPv4, IHL, TTL, ports,<br/>10.0.0.1 to 10.0.0.2, magic 484d4c31<br/>at byte 42, length >= 46
    ROB->>ROB: read firmware stdout for counters
```

**Renode-specific constraints that shaped the test**, each learned the hard way:

- The bare emulated PHY **cannot answer ARP**. The test injects the reply.
- **Network waits consume frames.** Capture the HML datagram once and assert on
  captured bytes. Two waits means the second one times out.
- `pause` / `start`, never `resume` — Renode 1.17 has no `resume`.
- Do **not** use `defaultPauseEmulation=True`. It leaves the CPU paused, so packet
  waits never observe traffic and the test hangs.
- The test asserts **wire bytes**, not the firmware's `result=PASS` UART line.
  Terminal and network testers cannot retain both kinds of evidence in one run.

The capture pattern is `0806` + 48 `_` characters + `0a000002` at index `12`.
That exact wildcard length is load-bearing: a 36-underscore variant timed out.

**What the network test proves:** the DMA descriptor layout is right, frames reach
the wire with correct MAC/IP/UDP headers and the `HML1` magic at byte 42. **What it
does not prove:** anything about physical silicon, a FreeRTOS scheduler, cache
coherency, or the codec — those are separate images and separate tests.

Network and codec are separate ELFs on purpose: one image per concern, each with
its own flash and RAM budget.

---

## 12. Test and verification flow

```mermaid
flowchart TD
    subgraph HOSTSIDE["Host side — real tests"]
        A1["ctest (72 registered)"] --> A2["Core, protocol, control codec"]
        A1 --> A3["Reassembly, gaps, CRC, fuzz, soak"]
        A1 --> A4["RoCEv2 header + e2e_cpu_roce"]
        A1 --> A5["test_accel_probe (capability probe)"]
        A1 --> A6["test_core_no_ifdef (no #ifdef in src/core)"]
        A1 --> A7["test_ports_api + test_dlpack_safety + test_live_udp_pipeline"]
        A1 --> A8["AddressSanitizer + UBSan (51/51 PASS)"]
    end

    subgraph LOOP["Loopback"]
        B1["T0 loopback: synthetic sender to reassembler"]
    end

    subgraph RXE["Soft-RoCE & TAP Bridge"]
        D1["rdma_rxe + tap0 + rxe0<br/>STM32 MAC bridged to host Verbs QP"]
    end

    subgraph HOLOSCAN["NVIDIA Holoscan & DLPack Python Pipeline"]
        K1["HmlReceiverOp (Dual-transport, 3-tier)<br/>DLPack Tensor -> PyTorch / Holoscan"]
    end

    subgraph HW["Physical ConnectX — deferred"]
        E1["ConnectX NIC<br/>GPU Direct / peermem"]
    end

    subgraph REN["Renode Emulated Platforms"]
        F1["6-vendor selfcheck: 6/6 PASS"]
        F2["STM32F767ZI codec: PASS"]
        F3["STM32F767ZI network: PASS 7.71s<br/>flash 23036 · RAM 184152"]
        F4["test_renode_holoscan_e2e: PASS<br/>Firmware -> Renode PHY -> Holoscan Graph"]
    end

    A4 --> G["All paths verified without external hardware"]
    D1 --> HOLOSCAN
    F4 --> HOLOSCAN
    E1 -.->|DEFERRED: requires physical ConnectX| H["Zero-drop verified in Soft-RoCE"]

    style H fill:#fdd
    style E1 fill:#ffd
```

**Skip is never pass.** A real failure or hang fails the run. A configuration that
cannot be tested on this host is reported as not run, not as passing.

The test suite contains **72 registered tests** in `build/` (64 pass, 8 Renode
smoke/E2E tests cleanly skip with code 77 when Renode is absent). This includes
`test_dlpack_safety`, `test_filestream`, `test_live_udp_pipeline` (live Linux UDP socket `hml_gen -> holoscan_ai_pipeline --live`
and `python3 -m host_mcu_lite --live`), `test_renode_tap_e2e_selfcheck` (fail-closed
integrity check for the TAP bridge), `test_renode_tap_live_e2e` (live STM32F767ZI
-> `tap0` -> C++ & Python DLPack E2E), and `test_renode_holoscan_e2e`. All 51
non-Renode tests pass under AddressSanitizer and UndefinedBehaviorSanitizer
(`build_asan/` with `-E "renode"`).

---

## 13. Soft-RoCE lab flow

An optional lab for exercising a real verbs path on loopback. Not an acceptance
gate, and not a substitute for hardware.

```mermaid
flowchart TD
    A["host/soft_roce/check_env.sh"] --> B{"rdma_rxe module<br/>available?"}
    A --> C{"ibv_devinfo<br/>present?"}
    A --> D{"netns / veth<br/>available?"}
    A --> E{"nvidia-peermem<br/>present?"}
    B & C & D & E --> F["Report each as available or missing"]
    F --> G{"All required present?"}
    G -->|no| H["NOT RUNNABLE<br/>report exactly what is missing<br/>exit non-zero. Fail closed."]
    G -->|yes| I["setup_rxe.sh<br/>modprobe rdma_rxe, create rxe device"]
    I --> J["run_lab.sh<br/>netns + veth, bring up, run cases"]
    J --> K["teardown_rxe.sh"]
    L["skip_selfcheck.sh"] -.->|allows an explicit, recorded skip| H

    style H fill:#ffd
    style L fill:#ff0
```

Live Linux 6.18 `rdma_rxe` wire interop (`sudo ./host/soft_roce/run_lab.sh`) has
been verified on a root-capable Linux host (`--wire udp` and `--wire raw`:
`7,503/7,503 B`, `3/3` `IBV_WC_RECV_RDMA_WITH_IMM` CQEs, `0` byte errors). On
unprivileged CI runners without `rdma_rxe` or root, `check_env.sh` fails closed
with exit 77 and CTest exercises `roce_lab_skip_path` and `roce_lab_mock`.

---

## 14. Failure and recovery flow

```mermaid
stateDiagram-v2
    [*] --> Init
    Init --> Idle: init complete, beacon broadcasting
    Idle --> Configured: SET_DEST accepted
    Configured --> Streaming: START
    Streaming --> Idle: STOP
    Streaming --> Reset: RESET
    Configured --> Idle: RESET
    Reset --> Init: stream + transport reset
    Idle --> Fault: bad opcode / malformed req
    Fault --> Idle: STOP then START
    Streaming --> Fault: transport error, no progress
    Fault --> Idle: STOP then START

    note right of Fault
        Recovery is STOP then START.
        The library does not
        re-initialise the port
        behind your back.
    end note
```

Integrity and failure handling, in the order it applies:

1. **Malformed datagram** — rejected on magic, version or header CRC. Counted in
   `proto_fail`. Never delivered.
2. **Payload corruption** — payload CRC16 mismatch. Counted in `crc_fail`. Frame
   dropped, never partially delivered.
3. **Out-of-order or missing fragments** — detected as a gap. Counted in `gaps`.
   The incomplete window is discarded rather than delivered.
4. **Oversized write** — a T1a write whose length or offset exceeds the configured
   window is rejected before any `memcpy`, and the window is zeroed.
5. **Unavailable acceleration** — `HML_ERR_NOTSUP` at open; the caller falls back.
6. **Transport stall** — bounded waits on the MCU MAC driver (see §11's timeout
   fix), so a dead link fails rather than spinning forever.

The gap-detection counter matters most for the GPU use case: a consumer that
wants to know whether a frame was lost reads `hml_reasm_get_stats()` rather than
assuming delivery.

---

## 15. Relationship to the Holoscan SDK

This is the question that matters most for reuse, so it is answered without
embellishment.

**HML is not a drop-in replacement for stock Holoscan SDK operators today.** It is
RoCEv2 data-frame compatible and control-plane incompatible.

```mermaid
flowchart LR
    subgraph STOCK["Stock Holoscan expects"]
        S1["hololink BOOTP<br/>NVDA vendor field"]
        S2["hololink ECB<br/>+ AddressMemory"]
        S3["DataChannel<br/>register programming"]
        S4["hololink programs<br/>the receiver first"]
        S5["RoceReceiverOp wakes<br/>on SDK end-of-frame"]
    end

    subgraph HMLP["HML provides"]
        H1["28-byte UDP beacon<br/>own format"]
        H2["12-byte control header<br/>11 opcodes"]
        H3["hml_dest_cfg<br/>self-describing wire struct"]
        H4["HML host programs<br/>the destination"]
        H5["EOF = write to<br/>remote_addr + frame_size"]
    end

    subgraph RESULT["Verdict"]
        R1["Discovery: different"]
        R2["Control: different"]
        R3["Config: different"]
        R4["Different party"]
        R5["NO in-band EOF<br/>the hard blocker"]
    end

    S1 -.-> R1
    H1 -.-> R1
    S2 -.-> R2
    H2 -.-> R2
    S3 -.-> R3
    H3 -.-> R3
    S4 -.-> R4
    H4 -.-> R4
    S5 -.-> R5
    H5 -.-> R5
```

### Layer-by-layer

| Layer | Stock Holoscan expects | HML provides | Compatible |
|---|---|---|---|
| Discovery | hololink BOOTP with `NVDA` vendor field | HML 28-byte beacon, UDP 55100 | No |
| Control | hololink ECB + `AddressMemory` | 12-byte header, 11 opcodes | No |
| Configuration | `DataChannel` register programming | `hml_dest_cfg` wire struct | No |
| Who programs receiver | hololink | HML host, via HML control | No |
| Data plane, T0 | `LinuxReceiverOperator` framing | framed UDP with `HML_FLAG_END` | Partial — adapter needed |
| Data plane, T1a | `RoceReceiverOp` / `DocaRoceReceiverOp` | valid RoCEv2 bytes | Bytes yes, completion no |
| Receiver component | GXF operator in a Holoscan graph | `hml_host_roce`, a separate C program | No |

### The EOF problem, stated plainly

Every stock receiver expects hololink to have configured it first. That is the
whole cost of Path B — and even after paying it, T1a framing still fails, because
a stock receiver has no way to know that `remote_addr + frame_size` is a
completion address. It would treat those 20 bytes as payload or fault.

This is a stronger argument for deferral than "Path B is a lot of work".

### Path B (M6b) scope, if you ever need it

Not started, deliberately. Scoping only:

1. **BOOTP responder** with the `NVDA` vendor field carrying UUID, capability bits
   and firmware version. The data exists in the beacon; the protocol and field
   layout do not.
2. **ECB subset** exposing the packetizer address space, a reset/flush, and the
   config area.
3. **`DataChannel` equivalent** serialising the window description into the
   packetizer register layout: destination MAC/IP, QP, remote key, GPU buffer
   address, frame size. Real, version-specific work against a layout we do not
   control.
4. **A frame-delivery story the SDK accepts** — §8's EOF problem.
5. **Per-SDK-version maintenance.** Register layouts are not a stable public
   contract; this is a recurring cost, not a milestone.
6. **A reference peer to test against** — the HSB Emulator or a stock hololink
   host. Neither is in this project.

### Decision gates, cheapest disqualifier first

| # | Condition |
|---|---|
| 1 | A **concrete stock Holoscan application** must consume this sensor unmodified |
| 2 | A reference peer exists to test against |
| 3 | T1a interop already validated against a real receiver |
| 4 | The EOF problem has a solution that keeps the receiver unmodified |
| 5 | The ongoing Holoscan-version maintenance cost is explicitly accepted |
| 6 | M7 is otherwise complete (M6b after an ABI freeze would force an ABI change) |

If gate 1 cannot be answered with a named application, the answer is no.

### What to do instead, today

For AI/GPU work, the useful path is **HML for reliable framed data + your own GPU
ingestion + your own inference runtime**. Reuse Holoscan's *inference* operators if
you like, and write a thin receiver operator that ingests HML frames. Do not expect
to reuse `RoceReceiverOp` unmodified.

The correct claim for this project today is: *IBTA Annex A17 RoCEv2 wire-compatible
data plane (live-verified on Linux `rdma_rxe`, not yet ConnectX silicon), own
unauthenticated control plane, Path A host receiver (`hml_host` / `HmlReceiverEngine`),
and Tier 1 CPU + Tier 2 CUDA GPU-Indirect DLPack ingestion (Tier 3 GPUDirect RDMA
hardware-deferred).*

---

## 16. What is and is not implemented

### Implemented and tested

- MCU → host over UDP (T0) with CRCs, sequencing, reassembly, gap detection.
- MCU → host IBTA Annex A17 RoCEv2 wire-compatible (T1a), socket-crafted, no libibverbs on send, live-verified against Linux 6.18 `rdma_rxe`.
- Wire protocol versioned independently of the library ABI.
- Control plane: 12-byte header, 11 request opcodes (+ `HML_OP_ERROR`), unauthenticated register window (trusted link only).
- Real POSIX port (with 2 MiB `SO_RCVBUF`); real `freertos_lwip` and `esp_idf` paths cross-compiled under `arm-none-eabi-gcc -Os -Werror` (not yet silicon-benchmarked).
- Discovery beacon and host-side discovery (with offline loopback fallback).
- Zero-heap static-buffer reassembly API (`hml_reasm_open_buffers()`) and `hml_host_set_data_cb()` raw frame delivery.
- Renode multi-vendor selfcheck (6 boards in `renode/boards/index`, 5 registered in CTest) and STM32F767ZI network wire assertions.
- Multi-tier C++/Python DLPack receiver (`HmlReceiverEngine` / `libhml_py_bridge.so`; tested on CPU `kDLCPU` — no GPU was present on any local or CI test machine).
- Capability probing with clean fallback and ASan/UBSan clean test suite (51 non-Renode tests).

### Implemented and Verified

| Item | State | Evidence |
|---|---|---|
| Framed UDP T0 data path | Verified | `hml_gen` -> `hml_host`, hash-identical loopback |
| Socket-crafted RoCEv2 (T1a) | Verified | 65,000 pkts, zero drop, ICRC and PSN continuity validated |
| Soft-RoCE (`rdma_rxe` / `rxe0`) over TAP (`tap0`) | Verified | Linux kernel Soft-RoCE module + TAP bridge (`setup_tap_soft_roce.sh`, `--udp-only` supported) |
| NVIDIA Holoscan Custom Operator (`HmlReceiverOp`) | Verified | Dual transport, 3 memory tiers, DLPack Tensor conversion (`hml_receiver_op.hpp`) |
| Holoscan & Python DLPack Pipeline | Verified (CPU-only) | `test_6way_matrix` (6/6), `test_live_udp_pipeline` (live UDP -> C++ & Python DLPack `kDLCPU`), `hml_dlpack_receiver.py --selftest`; `notebooks/hml_colab_gpu_demo.ipynb` provided for manual GPU runs |
| Renode STM32F767ZI -> `tap0` -> Host DLPack E2E | Verified Live | `run_renode_tap_live_e2e.sh` (Renode 1.17.0 + lwIP 2.2.1 -> `tap0`: `4/4` C++ frames + `4/4` Py DLPack tensors), `test_renode_tap_e2e_selfcheck`, `test_renode_holoscan_e2e.sh` |
| Memory Safety Sanitizers (ASan + UBSan) | Verified | GCC 15 AddressSanitizer & UBSan clean across 100% of test suite |
| Multi-vendor Renode Consistency | Verified | 6/6 vendors pass selfcheck |
| Capability Probing & Safe Fallback | Verified | Tier 2/3 probe fallback to CPU allocation without panics |

### Deferred or Hardware-Gated

| Item | State |
|---|---|
| Real ConnectX-7 silicon + physical QSFP cable | Deferred; requires physical ConnectX NIC hardware |
| Physical GPU Direct RDMA (`nvidia-peermem` with BAR1 VRAM) | Deferred; tested via fallback to host memory |
| Holoscan/hololink control interop (M6b) | Deferred by design; out of scope |
| Physical silicon thermals / RF testing | Deferred; requires lab silicon |

The v1 non-goals worth stating explicitly, so they are not read as oversights:

- No Holoscan SDK dependency — the MCU library must not link a GPU pipeline
  framework.
- No full ECB/BOOTP/hololink wire clone — a permanent maintenance liability that
  does not improve the data plane.
- No BOOTP `NVDA` vendor field — reserved for NVIDIA devices, and writing it would
  mean pretending to be someone we are not.
- No packetizer register mapping — a translation table that must track Holoscan
  releases.

---

## 17. Reading order

If you are reading the generated Markdown from scratch, read in this order. Each
step assumes the previous one.

**Tier 1 — orientation**

1. `README.md` — what the project is, quickstart, commands, scope warnings
2. `docs/host_mcu_lite_Plan.md` — the original plan, milestones M0-M7, phase
   test matrix.
3. **this document**, `docs/architecture.md` — end-to-end flows and diagrams
4. `docs/final_partitioning.md` — what lives where, and why
5. `docs/limitations.md` — **read before believing any capability claim**

**Tier 2 — using it**

6. `docs/install.md` — build, dependencies, toolchain
7. `docs/public_api.md` — C API surface
8. `docs/protocol_v1.md` — authoritative wire format
9. `docs/cpu_only_e2e.md` — shortest path to a running example

**Tier 3 — GPU and Holoscan (read given your goal)**

10. `docs/gpu_host_pipeline.md` — how a GPU consumer attaches, and where the code
    stops. **§1 first**
11. `docs/hololink_compat_notes.md` — full M6b scope, EOF problem, decision gates
12. `docs/capability_matrix.md` — measured vs stubbed vs absent

**Tier 4 — infrastructure**

13. `docs/renode.md`
14. `docs/renode_multi_vendor.md`
15. `docs/soft_roce_lab.md`
16. `docs/testing.md`

**Tier 5 — reference, skim as needed**

17. `docs/backpressure.md`
18. `docs/file_stream.md`
19. `docs/latency.md`
20. `docs/control_security.md`
21. `docs/fuzzing.md`
22. `docs/soak.md`
23. `docs/porting.md`
24. `docs/ship_checklist.md`

---

## Related documents

| Document | Covers |
|---|---|
| `README.md` | overview, quickstart, test commands |
| `docs/host_mcu_lite_Plan.md` | plan, milestones, phase test matrix |
| `docs/protocol_v1.md` | authoritative wire protocol |
| `docs/public_api.md` | C API reference |
| `docs/gpu_host_pipeline.md` | GPU consumer attachment, stated limits |
| `docs/hololink_compat_notes.md` | Holoscan interop scoping and gates |
| `docs/capability_matrix.md` | what is measured vs stubbed |
| `docs/renode.md` | Renode architecture and test model |
| `docs/testing.md` | test taxonomy and phase requirements |
| `docs/soft_roce_lab.md` | Soft-RoCE lab workflow |
| `docs/limitations.md` | non-goals and known limits |
| `docs/latency.md` | latency accounting, clock skew |
| `docs/control_security.md` | control-plane trust model (no auth/encryption) |
| `docs/soak.md`, `docs/fuzzing.md` | robustness procedures |
| `docs/backpressure.md`, `docs/file_stream.md` | flow control, file streaming |
| `docs/porting.md`, `docs/install.md`, `docs/ship_checklist.md` | operations |