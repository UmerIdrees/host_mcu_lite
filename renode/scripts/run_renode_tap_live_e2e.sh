#!/usr/bin/env bash
#
# run_renode_tap_live_e2e.sh -- True Live MCU-Emulation -> Linux TAP -> Host DLPack E2E.
#
# Bridges Renode's emulated STM32F767ZI (Cortex-M7 + Synopsys Ethernet MAC + lwIP 2.2.1
# + src/transports/udp/hml_udp.c at 10.0.0.1/24) over a real Linux TAP interface
# (default: tap0 at 10.0.0.2/24) directly into BOTH live host consumers:
#   1. C++ Holoscan Multi-Tier Pipeline (`holoscan_ai_pipeline --transport udp --live`)
#   2. Python DLPack Bridge (`python3 -m host_mcu_lite --live`, `HmlDLPackReceiver`)
#
# Unlike synthetic inject_test_frame() tests or standalone Robot PHY captures, this
# script runs NO synthetic ARP injection and NO mocked frames:
#   - lwIP emits a real ARP request onto tap0; the Linux kernel replies directly.
#   - lwIP emits real IPv4/UDP datagrams containing HML v1 frames (flags=START|END,
#     dual CRC-16/CCITT, 16-byte deterministic payload 0xA0..0xAF) to 10.0.0.2:<port>.
#   - Both host pipelines receive the datagrams off the kernel UDP socket, reassemble
#     and verify CRCs in hml_reasm, wrap them in DLPack tensors (kDLCUDA or kDLCPU),
#     and assert exact frame count, byte length (16 B), and payload prefix (0xA0..0xA3).
#
# Exit codes:
#   0  -- live Renode -> TAP -> C++ & Python DLPack E2E passed
#   77 -- prerequisite missing or forced skip (SKIP IS NEVER A PASS)
#   2  -- usage error (bad CLI arguments)
#   1  -- real execution, build, timeout, or payload verification failure

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
RENO_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
REPO_ROOT="$(cd "${RENO_DIR}/.." && pwd)"

SKIP_RC=77
: "${HML_RENODE_TAP_SKIP:=0}"
: "${HML_BUILD_DIR:=${REPO_ROOT}/build}"
: "${HML_LWIP_BASE:=${HOME}/hml_toolchain_cache/lwip}"
: "${HML_TAP_DEV:=tap0}"
: "${HML_TAP_HOST_IP:=10.0.0.2}"
: "${HML_RENODE:=}"
: "${HML_TAP_PORT:=5000}"
: "${HML_TAP_FRAMES:=4}"
: "${HML_TAP_TIER:=auto}"
: "${HML_TAP_TIMEOUT_SEC:=120}"
: "${HML_TAP_KEEP_LOG:=0}"

usage() {
  cat >&2 <<'EOF'
usage: run_renode_tap_live_e2e.sh [options]

Options:
  --build-dir DIR   CMake build directory (default: ./build or $HML_BUILD_DIR)
  --tap DEV         Linux TAP interface name (default: tap0 or $HML_TAP_DEV)
  --port PORT       UDP destination port (default: 5000)
  --frames N        Frames to send per live stage (default: 4)
  --tier TIER       Host memory tier: auto|cpu|gpu_indirect|gpu_direct (default: auto)
  --timeout SEC     Per-stage timeout in seconds (default: 120)
  --renode PATH     Explicit path to renode executable
  --keep-log        Preserve temporary logs on success
  -h, --help        Show this message

Prerequisites for a live run (missing any exits 77, skipped, never a pass):
  1. arm-none-eabi-gcc on PATH
  2. renode on PATH (or --renode / $HML_RENODE / /opt/renode / ~/renode)
  3. Prebuilt hard-float liblwip.a at $HML_LWIP_BASE/build/liblwip.a
  4. Linux TAP interface configured with 10.0.0.2/24:
       sudo ./examples/renode_soft_roce_e2e/setup_tap_soft_roce.sh --udp-only
  5. Host targets built in --build-dir (holoscan_ai_pipeline + libhml_py_bridge.so)
EOF
}

die()  { printf 'run_renode_tap_live_e2e.sh: [fail] %s\n' "$*" >&2; exit 1; }
udie() { printf 'run_renode_tap_live_e2e.sh: [usage] %s\n' "$*" >&2; usage; exit 2; }
skip() { printf 'run_renode_tap_live_e2e.sh: [skip] %s (a skip is not a pass)\n' "$*"; exit "${SKIP_RC}"; }

while [ "$#" -gt 0 ]; do
  case "$1" in
    --build-dir) [ "$#" -ge 2 ] || udie "--build-dir needs a value"; HML_BUILD_DIR="$2"; shift 2 ;;
    --tap)       [ "$#" -ge 2 ] || udie "--tap needs a value"; HML_TAP_DEV="$2"; shift 2 ;;
    --port)      [ "$#" -ge 2 ] || udie "--port needs a value"; HML_TAP_PORT="$2"; shift 2 ;;
    --frames)    [ "$#" -ge 2 ] || udie "--frames needs a value"; HML_TAP_FRAMES="$2"; shift 2 ;;
    --tier)      [ "$#" -ge 2 ] || udie "--tier needs a value"; HML_TAP_TIER="$2"; shift 2 ;;
    --timeout)   [ "$#" -ge 2 ] || udie "--timeout needs a value"; HML_TAP_TIMEOUT_SEC="$2"; shift 2 ;;
    --renode)    [ "$#" -ge 2 ] || udie "--renode needs a value"; HML_RENODE="$2"; shift 2 ;;
    --keep-log)  HML_TAP_KEEP_LOG=1; shift ;;
    -h|--help)   usage; exit 0 ;;
    *)           udie "unknown argument: $1" ;;
  esac
done

case "${HML_TAP_PORT}" in
  ''|*[!0-9]*) udie "--port must be a positive integer (1..65535), got '${HML_TAP_PORT}'" ;;
esac
HML_TAP_PORT=$((10#${HML_TAP_PORT}))
[ "${HML_TAP_PORT}" -ge 1 ] && [ "${HML_TAP_PORT}" -le 65535 ] \
  || udie "--port must be in 1..65535, got '${HML_TAP_PORT}'"
case "${HML_TAP_FRAMES}" in
  ''|*[!0-9]*) udie "--frames must be a positive integer, got '${HML_TAP_FRAMES}'" ;;
esac
HML_TAP_FRAMES=$((10#${HML_TAP_FRAMES}))
[ "${HML_TAP_FRAMES}" -ge 1 ] || udie "--frames must be >= 1, got '${HML_TAP_FRAMES}'"
case "${HML_TAP_TIMEOUT_SEC}" in
  ''|*[!0-9]*) udie "--timeout must be an integer >= 5, got '${HML_TAP_TIMEOUT_SEC}'" ;;
esac
HML_TAP_TIMEOUT_SEC=$((10#${HML_TAP_TIMEOUT_SEC}))
[ "${HML_TAP_TIMEOUT_SEC}" -ge 5 ] || udie "--timeout must be at least 5 seconds"
case "${HML_TAP_TIER}" in
  auto|cpu|gpu_indirect|gpu_direct) ;;
  *) udie "--tier must be auto|cpu|gpu_indirect|gpu_direct, got '${HML_TAP_TIER}'" ;;
esac

if [ "${HML_RENODE_TAP_SKIP}" = "1" ]; then
  skip "HML_RENODE_TAP_SKIP=1 is set (forced skip)"
fi

# ---- prerequisite probing (fail-closed -> exit 77) --------------------------
if ! command -v arm-none-eabi-gcc >/dev/null 2>&1; then
  skip "arm-none-eabi-gcc not found on PATH"
fi

if [ -z "${HML_RENODE}" ]; then
  RENODE_SEARCH="${HML_RENODE_DIR:+$HML_RENODE_DIR:}/opt/renode:${HOME}/renode:${HOME}/hml_toolchain_cache/renode_1.17.0-portable:${PATH}"
  HML_RENODE="$(PATH="${RENODE_SEARCH}" command -v renode 2>/dev/null || true)"
  if [ -z "${HML_RENODE}" ]; then
    for c in "${HOME}"/hml_toolchain_cache/renode*portable/renode /opt/renode/renode; do
      if [ -x "$c" ]; then HML_RENODE="$c"; break; fi
    done
  fi
fi
[ -n "${HML_RENODE}" ] || skip "renode executable not found (install Renode or pass --renode PATH)"
[ -x "${HML_RENODE}" ] || die "HML_RENODE=${HML_RENODE} is not executable"

[ -f "${HML_LWIP_BASE}/build/liblwip.a" ] \
  || skip "liblwip.a not found at ${HML_LWIP_BASE}/build/liblwip.a (set HML_LWIP_BASE)"

if ! command -v ip >/dev/null 2>&1; then
  skip "'ip' (iproute2) not found; cannot verify TAP device ${HML_TAP_DEV}"
fi
if ! ip link show "${HML_TAP_DEV}" >/dev/null 2>&1; then
  skip "TAP interface '${HML_TAP_DEV}' does not exist; create it with: sudo ./examples/renode_soft_roce_e2e/setup_tap_soft_roce.sh --udp-only"
fi
tap_addrs="$(ip -4 addr show dev "${HML_TAP_DEV}" 2>/dev/null || true)"
case "${tap_addrs}" in
  *"inet ${HML_TAP_HOST_IP}/"*) ;;
  *) skip "TAP interface '${HML_TAP_DEV}' does not have ${HML_TAP_HOST_IP}/24 configured; run: sudo ./examples/renode_soft_roce_e2e/setup_tap_soft_roce.sh --udp-only" ;;
esac

PIPELINE_BIN="${HML_BUILD_DIR}/examples/holoscan_ai_pipeline/holoscan_ai_pipeline"
PY_BRIDGE_LIB="${HML_BUILD_DIR}/examples/holoscan_operator/libhml_py_bridge.so"
[ -x "${PIPELINE_BIN}" ] || die "holoscan_ai_pipeline not built at ${PIPELINE_BIN}"
[ -f "${PY_BRIDGE_LIB}" ] || die "libhml_py_bridge.so not built at ${PY_BRIDGE_LIB}"

# ---- cleanup management -----------------------------------------------------
WORK_DIR="$(mktemp -d /tmp/hml_renode_tap_e2e.XXXXXX)"
RENODE_PID=""
RX_PID=""

stop_bg() {
  local pid="$1"
  if [ -n "${pid}" ] && kill -0 "${pid}" 2>/dev/null; then
    kill -TERM "${pid}" 2>/dev/null || true
    for _ in 1 2 3 4 5; do
      kill -0 "${pid}" 2>/dev/null || break
      sleep 0.2
    done
    kill -KILL "${pid}" 2>/dev/null || true
    wait "${pid}" 2>/dev/null || true
  fi
}

cleanup() {
  stop_bg "${RENODE_PID}"
  stop_bg "${RX_PID}"
  if [ "${HML_TAP_KEEP_LOG}" = "0" ] && [ -d "${WORK_DIR}" ]; then
    rm -rf "${WORK_DIR}"
  fi
}
trap cleanup EXIT INT TERM

wait_for_log_marker() {
  local log_file="$1"
  local marker="$2"
  local pid="$3"
  local tries=0
  while [ "${tries}" -lt 100 ]; do
    if [ -f "${log_file}" ] && grep -q "${marker}" "${log_file}"; then
      return 0
    fi
    if ! kill -0 "${pid}" 2>/dev/null; then
      return 1
    fi
    sleep 0.05
    tries=$((tries + 1))
  done
  return 1
}

echo "======================================================================"
echo "  Live Renode STM32F767ZI -> Linux TAP (${HML_TAP_DEV}) -> Host DLPack E2E"
echo "======================================================================"
echo "  Toolchain : $(command -v arm-none-eabi-gcc)"
echo "  Renode    : ${HML_RENODE}"
echo "  lwIP      : ${HML_LWIP_BASE}/build/liblwip.a"
echo "  TAP       : ${HML_TAP_DEV} (${HML_TAP_HOST_IP}/24)"
echo "  Target    : UDP port ${HML_TAP_PORT}, ${HML_TAP_FRAMES} frames, tier=${HML_TAP_TIER}"
echo "======================================================================"

# ---- Stage 1: Cross-compile STM32F767ZI network ELF -------------------------
TAP_OUT_DIR="${RENO_DIR}/build/stm32f767zi_tap"
ELF_PATH="${TAP_OUT_DIR}/stm32f767zi_net_demo.elf"
echo "[Stage 1/3] Cross-compiling STM32F767ZI live TAP firmware (${HML_TAP_FRAMES} frames -> 10.0.0.2:${HML_TAP_PORT})..."
"${SCRIPT_DIR}/build_vendor_net.sh" stm32f767zi \
  --out "${TAP_OUT_DIR}" \
  --frames "${HML_TAP_FRAMES}" \
  --port "${HML_TAP_PORT}" > "${WORK_DIR}/build.log" 2>&1 || {
    cat "${WORK_DIR}/build.log" >&2
    die "build_vendor_net.sh failed"
  }
[ -f "${ELF_PATH}" ] || die "expected ELF missing: ${ELF_PATH}"

TIMEOUT_MS=$((HML_TAP_TIMEOUT_SEC * 1000))
RESC_PATH="${SCRIPT_DIR}/stm32f767_tap_live.resc"

run_renode_stage() {
  local stage_name="$1"
  local rx_log="$2"
  local renode_log="$3"
  local ready_marker="$4"
  shift 4

  "$@" > "${rx_log}" 2>&1 &
  RX_PID=$!

  if ! wait_for_log_marker "${rx_log}" "${ready_marker}" "${RX_PID}"; then
    cat "${rx_log}" >&2
    die "${stage_name}: receiver failed to bind UDP port ${HML_TAP_PORT}"
  fi

  (
    cd "${REPO_ROOT}"
    exec "${HML_RENODE}" --disable-xwt --port -2 \
      -e "\$elf=@${ELF_PATH}; \$tap=\"${HML_TAP_DEV}\"; i @${RESC_PATH}"
  ) > "${renode_log}" 2>&1 &
  RENODE_PID=$!

  set +e
  wait "${RX_PID}"
  local rx_rc=$?
  set -e
  RX_PID=""

  stop_bg "${RENODE_PID}"
  RENODE_PID=""

  if [ "${rx_rc}" -ne 0 ]; then
    echo "--- ${stage_name}: receiver log ---" >&2
    cat "${rx_log}" >&2
    echo "--- ${stage_name}: renode log (tail) ---" >&2
    tail -n 60 "${renode_log}" >&2
    die "${stage_name} failed (exit ${rx_rc})"
  fi
}

# ---- Stage 2: Live Renode -> TAP -> C++ holoscan_ai_pipeline --live ---------
echo "[Stage 2/3] Live Renode (10.0.0.1) -> ${HML_TAP_DEV} (10.0.0.2:${HML_TAP_PORT}) -> holoscan_ai_pipeline --live..."
run_renode_stage "C++ holoscan_ai_pipeline --live" \
  "${WORK_DIR}/cpp_rx.log" \
  "${WORK_DIR}/cpp_renode.log" \
  "Listening for incoming sensor frames" \
  "${PIPELINE_BIN}" \
    --transport udp \
    --tier "${HML_TAP_TIER}" \
    --port "${HML_TAP_PORT}" \
    --frames "${HML_TAP_FRAMES}" \
    --expected-bytes 16 \
    --expect-sample 0xa3a2a1a0 \
    --timeout-ms "${TIMEOUT_MS}" \
    --live
echo "  [PASS] C++ holoscan_ai_pipeline received ${HML_TAP_FRAMES}/${HML_TAP_FRAMES} live CRC-verified frames off ${HML_TAP_DEV}"

# ---- Stage 3: Live Renode -> TAP -> Python HmlDLPackReceiver --live ---------
# Avoid `cmd | grep -q` under `set -o pipefail`: grep -q closes stdin on first
# match, sending SIGPIPE (141) to readelf/ldd/nm and returning false.
is_asan_instrumented() {
  local lib="$1"
  local info=""
  if command -v readelf >/dev/null 2>&1; then
    info="$(readelf -d "${lib}" 2>/dev/null || true)"
    case "${info}" in *libasan*) return 0 ;; esac
  fi
  if command -v ldd >/dev/null 2>&1; then
    info="$(ldd "${lib}" 2>/dev/null || true)"
    case "${info}" in *libasan*) return 0 ;; esac
  fi
  if command -v nm >/dev/null 2>&1; then
    info="$(nm -D "${lib}" 2>/dev/null || true)"
    case "${info}" in *__asan_*) return 0 ;; esac
  fi
  return 1
}

PY_STAGE_STATUS="PASS (${HML_TAP_FRAMES}/${HML_TAP_FRAMES} tensors, 16 B, a0a1a2a3)"
if is_asan_instrumented "${PY_BRIDGE_LIB}" && \
   case "${LD_PRELOAD:-}" in *asan*) false ;; *) true ;; esac; then
  echo "[Stage 3/3] [SKIP] ASan-instrumented libhml_py_bridge.so cannot dlopen in non-ASan python3 without LD_PRELOAD"
  PY_STAGE_STATUS="SKIPPED (ASan-instrumented libhml_py_bridge.so without LD_PRELOAD)"
else
  echo "[Stage 3/3] Live Renode (10.0.0.1) -> ${HML_TAP_DEV} (10.0.0.2:${HML_TAP_PORT}) -> Python HmlDLPackReceiver --live..."
  run_renode_stage "Python HmlDLPackReceiver --live" \
    "${WORK_DIR}/py_rx.log" \
    "${WORK_DIR}/py_renode.log" \
    "READY port=${HML_TAP_PORT}" \
    env PYTHONPATH="${REPO_ROOT}/python" HML_PY_BRIDGE_LIB="${PY_BRIDGE_LIB}" \
      python3 -m host_mcu_lite \
        --live \
        --port "${HML_TAP_PORT}" \
        --frames "${HML_TAP_FRAMES}" \
        --tier "${HML_TAP_TIER}" \
        --expect-bytes 16 \
        --expect-hex a0a1a2a3 \
        --timeout-ms "${TIMEOUT_MS}"
  echo "  [PASS] Python HmlDLPackReceiver received ${HML_TAP_FRAMES}/${HML_TAP_FRAMES} live DLPack tensors off ${HML_TAP_DEV}"
fi

echo "======================================================================"
echo "  LIVE RENODE -> TAP -> HOST DLPACK E2E: PASS"
echo "    Emulated MCU : STM32F767ZI (10.0.0.1, Synopsys MAC + lwIP 2.2.1)"
echo "    Linux TAP    : ${HML_TAP_DEV} (${HML_TAP_HOST_IP}:${HML_TAP_PORT})"
echo "    C++ Pipeline : ${HML_TAP_FRAMES}/${HML_TAP_FRAMES} frames (16 B, 0xa3a2a1a0)"
echo "    Py DLPack    : ${PY_STAGE_STATUS}"
echo "======================================================================"
if [ "${HML_TAP_KEEP_LOG}" = "1" ]; then
  echo "  Logs kept at: ${WORK_DIR}"
fi
exit 0
