# M3b -- Soft-RoCE (`rdma_rxe`) verbs lab

**Status: lab note only. No production performance claim of any kind is made
or implied by anything in this document.**

## 1. Purpose (and the limit of it)

This lab exists for one reason: to exercise the **ibverbs-level plumbing** --
`ibv_open_device`, PD/MR registration, QP bring-up, and CQ completion
delivery -- against a software RDMA NIC that any Linux box can create for
itself. `rdma_rxe` ("RXE", Soft-RoCE) is a kernel module that implements the
InfiniBand verbs API on top of an ordinary network device, so a single host can
host a two-sided lab with two namespaces, two veths and two rxe devices.

What this lab is **not**:

| | |
|---|---|
| Not a performance proxy | rxe executes in the kernel on a veth pair. It has no DMA engine, no hardware queue, no firmware. Any latency, bandwidth or jitter number produced here says nothing about a ConnectX NIC. |
| Not a prediction of GPU Direct RDMA | Whether GPU Direct works, and how fast, is a function of the GPU, the driver, GDRCOPY, PCIe topology and the NIC. rxe cannot address a GPU BAR at all. |
| Not the T1a data path | T1a (M3) is **socket-crafted RoCEv2** emitted by `src/transports/rocev2` and received by `host/roce_demux`. It never touches libibverbs. |
| Not an acceptance gate | The plan (`docs/host_mcu_lite_Plan.md`, M3b) marks Soft-RoCE "optional, correctness only". A green lab here adds no coverage to the T1a claim; a skipped lab costs the project nothing. |

Expected divergence, called out in the plan: *"T1a socket RoCE works but
Soft-RoCE diverges -> keep M3b lab-only (expected)."* rxe and a ConnectX NIC
are different implementations of the same verb semantics, and rxe will happily
accept or reject things a NIC would not. Treat any rxe surprise as a question
about rxe until a real NIC says otherwise.

## 2. Prerequisites

Nothing here is needed to build, install or test `host_mcu_lite`. The
library and its CTest suite must stay green on a machine with no RDMA at all.

To run the real lab you need:

1. **Linux with network namespaces** -- `CONFIG_NET_NS` (any distro kernel).
2. **Root** (`uid 0`), or `sudo` -- `ip netns`, `ip link add ... type veth`,
   `rdma link add ... type rxe` are all privileged.
3. **iproute2** -- `ip` (with netns support).
4. **rdma-core** -- the `rdma` CLI (`rdma link add ... type rxe`) and the
   ibverbs user-space tools `ibv_devinfo` (package name varies by distro:
   `libibverbs-utils`, `rdma-core`, or bundled with `infiniband-diags`).
   `ibstat` and `perftest` are optional.
5. **The `rdma_rxe` kernel module** -- `CONFIG_RDMA_RXE=m`. Usually shipped as
   `modules-extra` / `kernel-modules-extra` for your running kernel, or
   built out of tree from the `rxe` kernel drivers.
6. Optional: `iputils-ping` (connectivity check), `shellcheck` (lint).

Debian/Ubuntu sketch:

```sh
sudo apt-get install -y iproute2 rdma-core libibverbs-dev ibverbs-utils kmod \
                        linux-modules-extra-$(uname -r)
```

Fedora/RHEL sketch:

```sh
sudo dnf install -y iproute rdma-core libibverbs-utils kmod \
                     kernel-modules-extra-$(uname -r)
```

`check_env.sh` verifies all of this and names whatever is missing.

## 3. Files

| Path | Role |
|---|---|
| `host/soft_roce/lab_common.sh` | shared helpers; sourced, never executed; implements the exit-77 skip protocol |
| `host/soft_roce/check_env.sh` | read-only environment report; exit 0 = runnable, 77 = not |
| `host/soft_roce/setup_rxe.sh` | idempotently builds the two-namespace rxe lab |
| `host/soft_roce/teardown_rxe.sh` | removes it; safe to run twice |
| `host/soft_roce/hml_rxe_interop.c` | real wire-interop binary (`hml_rocev2` in `hml-a` -> `libibverbs` UC QP on `rxe_host` in `init_net`, `--wire udp` and `--wire raw`) |
| `host/soft_roce/run_lab.sh` | driver: report -> setup -> verify -> dump -> live `hml_rxe_interop` -> loopback pair -> teardown |
| `host/soft_roce/skip_selfcheck.sh` | CTest `roce_lab_skip_path`: proves every script fails closed |
| `host/soft_roce/artifacts/` | logs, git-ignored, created on demand |

## 4. Topology

```
 netns hml-a                          netns hml-b
 +-------------------------+         +-------------------------+
 | 10.200.0.1/24           |         |  10.200.0.2/24          |
 |   eth0 (veth-hml-a)     |=========|    eth0 (veth-hml-b)    |
 |     bound to rxe0       |  veth   |      bound to rxe1      |
 +-------------------------+         +-------------------------+
```

Names, addresses and MTU are overridable through the environment
(`HML_NS_A`, `HML_NS_B`, `HML_VETH_A`, `HML_VETH_B`, `HML_ETH_A`,
`HML_ETH_B`, `HML_RXE_A`, `HML_RXE_B`, `HML_IP_A`, `HML_IP_B`, `HML_CIDR`,
`HML_MTU`), so a second lab can coexist on one box.

## 5. Exact commands

```sh
cd host/soft_roce

# 1. Is the lab runnable here? (read-only)
./check_env.sh                      # 0 = runnable, 77 = not, 1 = report error
sudo ./check_env.sh                 # same, but as root

# 2. Everything at once, with teardown guaranteed by an EXIT trap
sudo ./run_lab.sh                   # add --keep to inspect the lab afterwards
./run_lab.sh --keep                 # keeps the namespaces up
sudo ./teardown_rxe.sh              # always safe, always idempotent

# 3. Force the skip path (no root, no RDMA, no modules) -- used by CTest
HML_RXE_SKIP=1 ./check_env.sh       # 77
HML_RXE_SKIP=1 ./run_lab.sh         # 77
```

Manual, step by step (what `setup_rxe.sh` does):

```sh
sudo ip netns add hml-a
sudo ip netns add hml-b
sudo ip link add veth-hml-a type veth peer name veth-hml-b
sudo ip link set veth-hml-a netns hml-a
sudo ip link set veth-hml-b netns hml-b
sudo ip -n hml-a link set veth-hml-a name eth0
sudo ip -n hml-b link set veth-hml-b name eth0
sudo ip -n hml-a addr add 10.200.0.1/24 dev eth0
sudo ip -n hml-b addr add 10.200.0.2/24 dev eth0
sudo ip -n hml-a link set eth0 mtu 1500 up
sudo ip -n hml-b link set eth0 mtu 1500 up
sudo ip -n hml-a link set lo up
sudo ip -n hml-b link set lo up
sudo modprobe rdma_rxe
sudo ip netns exec hml-a rdma link add rxe0 type rxe netdev eth0
sudo ip netns exec hml-b rdma link add rxe1 type rxe netdev eth0
sudo ip netns exec hml-a ibv_devinfo -d rxe0
sudo ip netns exec hml-b ibv_devinfo -d rxe1

# tear down
sudo ip netns del hml-a
sudo ip netns del hml-b     # also destroys their veth and rxe devices
```

CTest:

```sh
# the always-registered, always-passing skip-path test
ctest -R roce_lab_skip_path

# the real lab: opt in, then run as root
cmake -S . -B build -DHML_ENABLE_ROCE_LAB=ON
sudo -E cmake --build build && sudo -E ctest --test-dir build -R roce_lab
# or, without touching the cache:
HML_ENABLE_ROCE_LAB=1 cmake -S . -B build && sudo -E ctest --test-dir build -R roce_lab
```

`roce_lab` is **not** registered by default, so a plain `ctest` run never needs
root, RDMA or `rdma_rxe`. Verified: a default configure lists two `roce_lab*`
tests (`roce_lab_skip_path` and `roce_lab_mock`, both passing), and
`-DHML_ENABLE_ROCE_LAB=ON` (or `HML_ENABLE_ROCE_LAB=1` in the environment)
adds `roce_lab`, which reports `Skipped` -- never `Failed` -- on a box
without the lab.

Note: `host/soft_roce/CMakeLists.txt` also calls `enable_testing()` locally so
it stays self-contained even if configured standalone.

Lint: the scripts are POSIX-bash clean and shellcheck-clean. Lint them with
source following enabled, because `lab_common.sh` is sourced:

```sh
shellcheck -s bash -x host/soft_roce/*.sh      # -x is required (SC1091 otherwise)
```

## 6. Expected `ibv_devinfo` output shape

Shape only -- exact strings, GIDs, ports and `vendor_id` are host- and
version-dependent and are deliberately not pinned:

```
hml_a# ibv_devinfo -d rxe0
hca_id:   rxe0                          <- MUST be rxe0 inside netns hml-a
  transport:            InfiniBand (0)
  fw_ver:                0.0.0
  node_guid:             fe80:0000:0000:0000
  sys_image_guid:        fe80:0000:0000:0000
  vendor_id:             0x0000
  vendor_part_id:        0x0000
  hw_ver:                0x0
  ...
  phys_port_cnt:         1
    port:   1
      state:            PORT_ACTIVE (4)
      max_mtu:          1024 (Active)
      ...
      GID[  0]:          0/fe80::<hml-a eth0 link-local>   <- the GID rxe derives
      port_lid:          1
      port_lmc:          0x00
      link_layer:        Ethernet
      ...
  total_mr:              N        <- grows with registered MRs
```

Expectations `run_lab.sh` actually asserts:

* `ibv_devinfo -d rxe0` **exits 0** inside `netns hml-a`;
* its output **contains the string `rxe0`**;
* its output **contains a `GID` line** (else a warning, not a failure);
* the same for `rxe1` inside `netns hml-b`.

Two rxe specifics worth knowing before you chase a "failure":

* the GID is derived from the link-local IPv6 address of the bound netdev, so
  it changes every time the veth is recreated;
* if IPv6 is disabled in the namespace, the GID may print as
  `0/0000:0000:0000:0000:0000:0000:0000:0000`. That is still a valid rxe GID
  and still a working lab.

## 7. Skip behaviour (fail closed, never fail CI)

Every script in this directory fails closed with **exit 77** -- CTest's
"skipped" return code -- when a prerequisite is missing, and every skip
message names the missing item:

```
  [skip] required tool 'rdma' not found in PATH. Missing: 'rdma'. (rdma-core ...)
  [skip] M3b Soft-RoCE lab is OPTIONAL; failing closed, CI continues.
```

The skip triggers on: `HML_RXE_SKIP=1`; non-root; `ip`/`rdma`/`modprobe`
missing; `ip netns` unusable; `rdma_rxe` absent or unloadable; `ibv_devinfo`
missing. `roce_lab` carries `SKIP_RETURN_CODE 77`, so an under-provisioned
runner reports *Skipped*, never *Failed*.

Two tests exist:

* **`roce_lab_skip_path`** -- always registered, **always expected to pass**.
  It runs `skip_selfcheck.sh`, which invokes `check_env.sh`, `setup_rxe.sh`,
  `teardown_rxe.sh` and `run_lab.sh` with `HML_RXE_SKIP=1`, requires exit 77
  from each, and additionally asserts that the forced-skip path created no
  `artifacts/` directory. It needs no root, no RDMA and no network, and it
  fails loudly if the skip path ever stops working -- a lab that cannot fail
  closed is not trustworthy.
* **`roce_lab`** -- registered only with `-DHML_ENABLE_ROCE_LAB=ON` (or
  `HML_ENABLE_ROCE_LAB` in the environment). It needs root and `rdma_rxe`.

`artifacts/` holds the `ibv_devinfo`, `ibstat` and loopback logs from a real
run and is git-ignored via `host/soft_roce/.gitignore`.

## 8. M3 socket-RoCE loopback sanity pair

Step (e2) of `run_lab.sh` looks for already-built M3 binaries in `$HML_BUILD_DIR`
(when set), `../../build`, and `../build`:

* `hml_gen_roce` -- the T1a emitter CLI (socket-crafted RoCEv2);
* `hml_host_roce` -- the T1a receiver CLI (`host/roce_demux`).

If both exist, the pair is run over loopback (`127.0.0.1`) with the receiver's
documented defaults -- port **14791**, window_base **0x100000**, window_len
**65536**, frame_size **9000**, rkey **0xDEADBEEF** -- and the resulting logs
are saved to `artifacts/`. Note that 14791 is a separate mirror of
`HML_ROCE_PORT` (4791) so loopback demux tests do not collide with the kernel
`rdma_rxe` listener bound to UDP 4791.

If the emitter CLI is not built, step (e) **skips with a message and the lab
still passes**. In-tree, M3 loopback coverage does not depend on this lab at
all: run `ctest -R roce`, which drives `tests/m3/test_roce_e2e` (the same
emitter into the same demux) plus the golden-wire and ICRC tests.

## 9. IBTA Annex A17 RoCEv2 wire layout & live `rdma_rxe` interop

`src/transports/rocev2/hml_rocev2.c` and `host/roce_demux/hml_roce_demux.c`
implement the standard **IBTA Volume 1 + Annex A17** IPv4 RoCEv2 wire format:

```
off 28  12  BTH    [0]     OpCode: 0x2A (UC WRITE_ONLY), 0x2B (UC WRITE_ONLY_WITH_IMM),
                                   0x0A (RC WRITE_ONLY), 0x0B (RC WRITE_ONLY_WITH_IMM)
                   [1]     SE(1) | M(1) | PadCnt(2) | TVer(4)
                   [2..3]  P_Key (BE, default 0xFFFF)
                   [4]     Resv8a / FECN|BECN|Resv6 (0x00 on wire, 0xFF in ICRC)
                   [5..7]  DestQP (24-bit BE)
                   [8]     AckReq(1) | Resv7(7)
                   [9..11] PSN (24-bit BE)
off 40  16  RETH   [0..7]  Virtual Address (BE u64)
                   [8..11] R_Key (BE u32)
                   [12..15] Unpadded DMALen (BE u32)
off 56  0|4 ImmDt  Optional 4-byte BE Immediate Data (opcodes 0x2B / 0x0B)
        len        RDMA Write payload + 0..3 B zero alignment padding
        4   ICRC   IBTA Annex A17 Invariant CRC (8x 0xFF LRH seed 0xDEBB20E3,
                   masked IPv4 ToS/TTL/csum, UDP csum, BTH[4]), stored LITTLE-endian
```

### Live `hml_rocev2` -> Linux Kernel `rdma_rxe` Wire-Interop (`hml_rxe_interop`)

Step `(e)` of `run_lab.sh` runs `build/host/soft_roce/hml_rxe_interop` across a
real `veth` wire from `netns hml-a` (`10.200.1.1`) into `init_net` (`10.200.1.2`
bound to `rxe_host`, where Linux `rdma_rxe` binds its UDP/4791 kernel listener
`rxe_udp_encap_recv`):

1. Receiver (`init_net`) opens a **native `libibverbs` UC QP** on `rxe_host`
   (`HML_HAVE_IBVERBS=1`), registers a 64 KiB `ibv_mr` poisoned with `0xA5`,
   auto-selects the IPv4-mapped `::ffff:10.200.1.2` RoCEv2 GID, transitions
   `RESET -> INIT -> RTR -> RTS` with remote GID `::ffff:10.200.1.1`, and
   exports `QP`, `R_Key`, and `VA`.
2. Sender (`netns hml-a`) runs **`src/transports/rocev2/hml_rocev2.c`** (zero
   `libibverbs`) with `pmtu=1024`, `emit_meta=false`, `use_imm=true`, streaming
   `3 x 2501 B` frames (4 packets per frame, `PadCnt=3`, final packet opcode
   `0x2B` + `ImmDt`) in **both** `--wire udp` (unprivileged UDP socket +
   `IP_PMTUDISC_DO` + `SO_NO_CHECK`) and `--wire raw` (`SOCK_RAW + IP_HDRINCL`).
3. Receiver polls the real kernel CQ (`ibv_poll_cq`) and asserts `3/3`
   `IBV_WC_RECV_RDMA_WITH_IMM` completions with exact `imm_data` and **0 byte
   errors** across all `7,503` DMA-written bytes in the kernel MR.

Verified live on Linux `6.18.0-061800-generic` (Ubuntu 26.04 LTS, `rdma_rxe`):
- `--wire udp`: `RXE_INTEROP_PASS dev=rxe_host qp=0x000011 frames=3 total_bytes=7503 imm_cqes=3 byte_errors=0`
- `--wire raw`: `RXE_INTEROP_PASS dev=rxe_host qp=0x000012 frames=3 total_bytes=7503 imm_cqes=3 byte_errors=0`

## 10. What a user must do to run the real lab

```sh
sudo apt-get install -y iproute2 rdma-core libibverbs-dev ibverbs-utils kmod \
                        linux-modules-extra-$(uname -r)   # or the dnf equivalent
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DHML_WARNINGS_AS_ERRORS=ON
cmake --build build -j$(nproc)
sudo modprobe rdma_rxe
cd host/soft_roce
sudo ./run_lab.sh            # report -> setup -> verify -> live rxe interop -> teardown
```

Exit 0 means the lab came up and the devices were verified. The log files
under `artifacts/` are the evidence. **Read them as plumbing evidence only:
Soft-RoCE results do not predict ConnectX or GPU Direct performance.**

## 11. Renode Emulated MCU to Linux TAP / Soft-RoCE Bridging

For end-to-end microcontroller emulation where the emulated STM32F767ZI Synopsys Ethernet MAC (`02:00:00:00:00:01`, `10.0.0.1/24`) streams real HML v1 UDP frames directly into host receivers over a Linux TAP interface (`tap0`, `10.0.0.2/24`):

1. **Host Setup:** Run [`examples/renode_soft_roce_e2e/setup_tap_soft_roce.sh`](../examples/renode_soft_roce_e2e/setup_tap_soft_roce.sh):
   ```sh
   # TAP + Soft-RoCE (tap0 + rxe0):
   sudo ./examples/renode_soft_roce_e2e/setup_tap_soft_roce.sh
   # Or TAP only for live Renode T0 UDP -> Host DLPack E2E (no rdma_rxe required):
   sudo ./examples/renode_soft_roce_e2e/setup_tap_soft_roce.sh --udp-only
   ```
   This provisions `tap0` with `10.0.0.2/24` owned by the invoking user (and optionally loads `rdma_rxe` and binds `rxe0` to `tap0`).

2. **Automated Live Renode -> `tap0` -> Host DLPack E2E:** Run [`renode/scripts/run_renode_tap_live_e2e.sh`](../renode/scripts/run_renode_tap_live_e2e.sh):
   ```sh
   ./renode/scripts/run_renode_tap_live_e2e.sh
   ```
   This cross-compiles `stm32f767zi_net_demo.elf` (with `HML_FLAG_START | HML_FLAG_END` and host-order UDP destination port `5000`), launches [`renode/scripts/stm32f767_tap_live.resc`](../renode/scripts/stm32f767_tap_live.resc) headless attached to `tap0`, and verifies real CRC-checked frames arriving over `tap0` in both `holoscan_ai_pipeline --live` and Python `HmlDLPackReceiver --live` (real Linux kernel ARP resolution, zero synthetic ARP injection).

3. **Manual Renode VM / Benchmark Scripts:** You can also launch [`renode/scripts/stm32f767_rxe.resc`](../renode/scripts/stm32f767_rxe.resc) manually (transitioning `rxe0` from `POLLING` to `PORT_ACTIVE (4)` once `/dev/net/tun` is opened) or run [`examples/renode_soft_roce_e2e/test_all_control_data_high_speed.sh`](../examples/renode_soft_roce_e2e/test_all_control_data_high_speed.sh).
