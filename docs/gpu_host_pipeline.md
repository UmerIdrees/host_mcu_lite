# From a sensor to a GPU: what hml actually gives you

**Status (v0.2.0): CPU ingestion (`hml_host`, `hml_reasm`, `kDLCPU` DLPack) is
implemented and tested on CPU-only local/CI hosts. CUDA GPU-Indirect ingestion
(`HmlReceiverEngine` / `libhml_py_bridge.so` -> `cudaHostAlloc` pinned RAM ->
`cudaMemcpyAsync` -> DLPack `kDLCUDA`) is implemented behind conditional
`__has_include(<cuda_runtime.h>)` compilation and packaged in
`notebooks/hml_colab_gpu_demo.ipynb` for manual runs, but no GPU was present on
any local or CI test machine. GPUDirect RDMA (`nvidia-peermem` + physical
ConnectX BAR1) remains hardware-deferred and unbenchmarked.**

## 1. The claim being made, and the one not being made

The core C11 library (`src/`) has zero CUDA dependency and moves CRC-checked,
reassembled frames over UDP or RoCEv2. On top of `hml_reasm` and `hml_verbs_rx`,
`examples/holoscan_operator/` provides an optional C++/Python bridge
(`HmlReceiverEngine`, `HmlReceiverOp`, and `libhml_py_bridge.so`) that stages
received frames into pinned host RAM (`cudaHostAlloc`), copies them to VRAM via
`cudaMemcpyAsync`, and exports zero-copy DLPack (`kDLCUDA`) tensors to PyTorch
or NVIDIA Holoscan.

What is **and is not** claimed:

| Layer | Reality in `v0.2.0` |
|---|---|
| Core C11 library (`src/`) | **Zero GPU/CUDA dependencies.** `src/accel/` only probes capabilities and opens `HML_ACCEL_HOST_MR`; `hml_accel_open(HML_ACCEL_GPU)` still returns `HML_ERR_NOTSUP` because the C core never links the CUDA driver API. |
| `host/hml_host` | **CPU receiver & monitor.** Exposes both the original hash callback (`hml_host_set_frame_cb`) and a raw-bytes callback (`hml_host_set_data_cb`, plus `--dump FILE` on the CLI; see §3). |
| `examples/holoscan_operator/` (`HmlReceiverEngine` + `libhml_py_bridge.so`) | **Implemented (Tier 1 CPU tested; Tier 2 GPU-Indirect conditional/untested in CI).** Uses `hml_reasm` directly to receive raw frame bytes, copies into pinned host memory (`cudaHostAlloc`), transfers to VRAM (`cudaMemcpyAsync`), and exports standard DLPack (`kDLCUDA` / `kDLCPU`) tensors. Automated local/CI runs execute on CPU (`kDLCPU`) because no GPU was present; `notebooks/hml_colab_gpu_demo.ipynb` is provided for manual Colab T4 runs. |
| GPUDirect RDMA (Tier 3 / `nvidia-peermem` + ConnectX) | **Hardware-deferred / unbenchmarked.** Auto-fallback drops cleanly to GPU-Indirect or CPU when `nvidia-peermem` or a ConnectX NIC is absent. No physical ConnectX or GPUDirect benchmark exists in this repo yet. |

## 2. The path that exists today

Two receivers, both real, both in this tree.

### 2.1 UDP T0 — `host/hml_host`

```
sender (hml_stream_send_frag)
  -> hml_udp_send_frag            src/transports/udp/hml_udp.c
  -> hml_sock_send               ports/posix/hml_port_posix.c
  -> wire: HML header | payload | CRC16

receiver (host/hml_host/hml_host.c)
  -> hml_sock_recv               one datagram, <= HML_MAX_FRAG_SIZE
  -> hml_reasm_feed_datagram     magic/version/header-CRC, seq + frag ordering,
                                  gap detection, payload CRC16
  -> hml_reasm EOF callback      (stream_id, frame_seq, frame, frame_bytes)
  -> host_on_frame               counters + hml_fnv1a32(frame, frame_bytes)
  -> hml_host_data_cb            (stream_id, frame_seq, frame_data, frame_bytes)  [optional]
  -> hml_host_frame_cb           (stream_id, frame_seq, frame_bytes, hash)        [optional]
```

`hml_host_poll()` blocks for at most `timeout_ms` on the first datagram, then
drains the socket queue with zero-timeout reads. The reassembler is
single-threaded and owns its buffer; the callback fires from inside
`hml_reasm_feed_datagram`, so a slow callback stalls that receiver. There is one
socket, one reassembler, one stream — v1 is thread-affine by design.

### 2.2 RoCEv2 T1a — `host/roce_demux`

`hml_roce_rx_open()` / `hml_roce_rx_poll()` take an `hml_roce_eof_cb` of
`(ctx, frame_seq, frame, n, crc32)`. This callback **does** receive the frame
bytes, and the receiver copies payload into a window it owns, tracking
`psn_gaps` and `meta_drops`. T1a is socket-crafted: it builds BTH/RETH/ICRC in
user space and never touches libibverbs.

### 2.3 What the data is

An HML frame is `HML_FRAME_HDR_SIZE` bytes of big-endian header, a payload of
at most `HML_MAX_FRAG_PAYLOAD` per datagram, and a 2-byte CRC16 over the
payload. A logical frame is the reassembly of all fragments sharing a
`stream_id`/`seq` run, up to `HML_MAX_FRAME_SIZE` (1 MiB). Payload is
**uninterpreted**: hml moves bytes and checks their integrity, and has no idea
what a sensor produced them.

## 3. Getting raw frame bytes (`hml_host_set_data_cb` vs. `hml_reasm` directly)

Originally `hml_host` only exposed `hml_host_frame_cb` (which receives an FNV-1a
hash without the payload pointer). `host/hml_host/hml_host.h` now exposes **both**
callbacks:

```c
typedef void (*hml_host_frame_cb)(void *ctx, uint16_t stream_id, uint32_t frame_seq,
                                  size_t frame_bytes, uint32_t hash);

typedef void (*hml_host_data_cb)(void *ctx, uint16_t stream_id, uint32_t frame_seq,
                                 const uint8_t *frame_data, size_t frame_bytes);
```

Registering `hml_host_set_data_cb()` (or passing `--dump FILE` to the `hml_host`
CLI) surfaces the raw reassembled frame bytes (valid only for the duration of
the callback). Alternatively, a GPU/AI consumer that wants zero extra wrapper
overhead can own `hml_reasm` directly—which is what
`examples/firmware_dropin/linux/` and `examples/holoscan_operator/hml_receiver_op.hpp`
do.

## 4. How the GPU consumer attaches (and what remains hardware-deferred)

The shipped optional GPU-Indirect bridge in `examples/holoscan_operator/`
follows this exact architecture on top of `hml_reasm` (and `hml_verbs_rx`):

### 4.0 Core `src/accel/` stays CUDA-free by design

`src/accel/` is the existing GPU-adjacent layer, and its current state is a
deliberate refusal rather than an implementation. `hml_accel_open(HML_ACCEL_GPU)`
returns `HML_ERR_NOTSUP` on every build, including on a machine with
`nvidia-peermem` loaded, because registering GPU BAR1 would require linking the
CUDA driver API. What it does provide is `HML_ACCEL_HOST_MR`: an ibverbs
device/PD with a registered host memory region, when CMake finds both
`<infiniband/verbs.h>` and libibverbs. That is the natural place to hang a
zero-copy receive path, and its own header is careful to say that a registered
region is not a ConnectX data path and a loaded peermem module is not proof of
peer capability. `docs/capability_matrix.md` keeps every such claim at "not
present" until someone measures it on real hardware.

### 4.1 A receiver that surfaces the bytes

Either use `hml_reasm` directly or register `hml_host_set_data_cb()` (section 3).
Either way the frame pointer is **valid only for the duration of the callback**
— it points into the reassembler's buffer and is reused on the next frame. A GPU
consumer must either copy or submit within the callback, never retain the pointer.

### 4.2 A device-transfer step

Three options, none of them free:

| Approach | Status in `v0.2.0` | Note |
|---|---|---|
| `cudaHostAlloc` pinned staging + `cudaMemcpyAsync` (**Tier 2 GPU-Indirect**) | **Implemented (untested in CPU-only CI)** (`examples/holoscan_operator/hml_receiver_op.hpp` + `libhml_py_bridge.so`) | Reassembles frame via `hml_reasm`, copies to pinned host buffer, transfers asynchronously to VRAM when built with CUDA, and falls back to `kDLCPU` otherwise. No GPU was present on any local or CI test machine; `notebooks/hml_colab_gpu_demo.ipynb` provides a manual Colab run path. |
| `cudaMemcpy` from pageable memory | Superseded by Tier 2 pinned buffer | Fallback only if `cudaHostAlloc` fails. |
| GPUDirect RDMA (**Tier 3**) | **Hardware-deferred** | Requires physical ConnectX NIC + `nvidia-peermem` + PCIe BAR1. Code path probes and automatically falls back to Tier 2/Tier 1; no physical GPUDirect hardware benchmark exists yet. |

The reassembly buffer is a `malloc`'d `hml_max_frame` region. Pinning or
registering it is the natural thing to try first, but the frame pointer moves
per frame and the buffer is reused, so the registration would have to cover the
whole buffer and the consumer would still need to tell the device where in it
the frame landed.

### 4.3 Keeping up, or not

hml reassembles on a single thread with no queue between reassembly and the
callback. A GPU submit that takes longer than the inter-frame interval will
back-pressure into the socket receive path, and UDP will drop. Whether a given
pipeline can absorb that depends entirely on the sensor rate, which this
project has no opinion about. `docs/backpressure.md` covers the stream side;
nothing here measures the receive side against a device.

### 4.4 Ordering and integrity, for free

Whatever a GPU consumer does, two properties are already handled upstream and
should not be re-implemented: a corrupt datagram is **dropped, never
delivered** (magic, version, header CRC and payload CRC16 are all checked
before a callback fires), and out-of-order fragments are detected as a gap via
`hml_reasm_stats.gaps`. A GPU consumer gets whole, CRC-checked, in-order
frames — or a counter that says one went missing.

The integrity guarantee is over the **wire bytes only**. It says a frame arrived
intact; it says nothing about whether the sensor produced sensible values.

## 5. How to try it today, honestly

Without writing a line of CUDA, the loop is: own a `hml_reasm`, feed it
datagrams from `hml_sock_recv`, and do whatever you like in the EOF callback.
`examples/firmware_dropin/linux/linux_main.c` is ~250 lines of exactly that,
including the frame layout and the fail-closed corrupt-frame check. Copy it as a
starting point rather than using `hml_host` and being surprised by the hash.

To see the reassembler's own view of stream health:

```c
hml_reasm_stats st;
hml_reasm_get_stats(reasm, &st);
/* st.frames_ok, st.frames_dropped, st.frags_recv,
   st.gaps, st.crc_fail, st.proto_fail */
```

And the EOF-latency histogram, which is the one performance-shaped number hml
does measure, and measures on the CPU:

```c
hml_latency lat;
hml_reasm_get_latency(reasm, &lat);
```

Treat that histogram as meaningless if the sender's clock and the receiver's are
different domains; `hml_reasm` records those samples as skew and discards them.
See `docs/latency.md`.

## 6. Related reading

- `docs/final_partitioning.md` — the component split and the port contract.
- `docs/soft_roce_lab.md` — the Soft-RoCE lab, and why it says nothing about
  GPUDirect or about a real NIC.
- `docs/protocol_v1.md` — the wire format, header layout and CRC coverage.
- `docs/limitations.md` — the project's own list of what is not finished.
- `docs/backpressure.md` — stream-side flow control.
