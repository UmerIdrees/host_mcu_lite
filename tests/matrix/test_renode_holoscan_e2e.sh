#!/usr/bin/env bash
#
# test_renode_holoscan_e2e.sh -- Integrated End-to-End Test Suite:
# Renode Emulated MCU -> Wire Datagrams -> NVIDIA Holoscan Application Graph.
#
# Asserts:
#   1. Cross-compilation of ARM Cortex-M7 network firmware (Synopsys MAC + lwIP).
#   2. Renode physical layer emulation with ARP resolution and wire packet assertions.
#   3. Live Network Ingestion into Holoscan + Python DLPack:
#        - When Linux TAP (tap0, 10.0.0.2/24) is provisioned: TRUE live MCU-emulation
#          -> tap0 -> holoscan_ai_pipeline --live + Python HmlDLPackReceiver --live.
#        - When tap0 is absent (e.g. non-root run): explicit note that TAP wire stage
#          was skipped, falling back to live loopback UDP (hml_gen -> holoscan_ai_pipeline --live)
#          so Stage 3 still exercises real sockets + hml_reasm (never silently claiming TAP).
#   4. Verbs RoCEv2 pipeline self-test (RC QP -> DLPack -> MockInferenceOp).
#

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"
BUILD_DIR="${1:-${HML_BUILD_DIR:-${ROOT_DIR}/build}}"
PIPELINE_BIN="${BUILD_DIR}/examples/holoscan_ai_pipeline/holoscan_ai_pipeline"
GEN_BIN="${BUILD_DIR}/adapters/synthetic/hml_gen"
TAP_DEV="${HML_TAP_DEV:-tap0}"
TAP_HOST_IP="${HML_TAP_HOST_IP:-10.0.0.2}"
LWIP_BASE="${HML_LWIP_BASE:-${HOME}/hml_toolchain_cache/lwip}"

# Toolchain discovery: search standard install paths, user overrides, or existing PATH
for _extra_dir in \
  "${HML_RENODE_DIR:-}" \
  "${HML_RENODE_PYTHON_PATH:-}" \
  "/opt/renode" \
  "${HOME}/renode" \
  "${HOME}/.renode_venv/bin" \
  "${HOME}/hml_toolchain_cache/renode_1.17.0-portable" \
  "${HOME}/hml_venv/bin" \
  "${HOME}/.local/bin"; do
  if [ -n "${_extra_dir}" ] && [ -d "${_extra_dir}" ]; then
    export PATH="${_extra_dir}:${PATH}"
  fi
done

SKIP_RC=77
: "${HML_RENODE_E2E_SKIP:=0}"

echo "======================================================================"
echo "  Integrated Renode MCU to NVIDIA Holoscan AI Application E2E Test"
echo "======================================================================"

if [ "${HML_RENODE_E2E_SKIP}" = "1" ]; then
  echo "[SKIP] HML_RENODE_E2E_SKIP=1 is set (a skip is not a pass)." >&2
  exit ${SKIP_RC}
fi

# Toolchain prerequisite check (fail-closed / skip protocol)
if ! command -v arm-none-eabi-gcc >/dev/null 2>&1; then
  echo "[SKIP] arm-none-eabi-gcc not found. Skipping Renode MCU test (a skip is not a pass)." >&2
  exit ${SKIP_RC}
fi

RENODE_BIN="$(command -v renode 2>/dev/null || true)"
if [ -z "${RENODE_BIN}" ]; then
  echo "[SKIP] renode executable not found. Skipping Renode MCU test (a skip is not a pass)." >&2
  exit ${SKIP_RC}
fi

RENODE_TEST_BIN="$(dirname "${RENODE_BIN}")/renode-test"
if [ ! -x "${RENODE_TEST_BIN}" ]; then
  RENODE_TEST_BIN="$(command -v renode-test 2>/dev/null || true)"
fi
if [ -z "${RENODE_TEST_BIN}" ] || [ ! -x "${RENODE_TEST_BIN}" ]; then
  echo "[SKIP] renode-test wrapper not found. Skipping Renode MCU test (a skip is not a pass)." >&2
  exit ${SKIP_RC}
fi

if ! python3 -c 'import robot, psutil, yaml' >/dev/null 2>&1; then
  echo "[SKIP] python3 cannot import robot, psutil, yaml required by renode-test (a skip is not a pass)." >&2
  exit ${SKIP_RC}
fi

if [ ! -f "${LWIP_BASE}/build/liblwip.a" ]; then
  echo "[SKIP] liblwip.a not found at ${LWIP_BASE}/build/liblwip.a. Skipping Renode MCU test (a skip is not a pass)." >&2
  exit ${SKIP_RC}
fi

echo "  Toolchain : $(command -v arm-none-eabi-gcc)"
echo "  Renode    : ${RENODE_BIN}"
echo "  lwIP      : ${LWIP_BASE}/build/liblwip.a"
echo "======================================================================"

WORK_DIR="$(mktemp -d /tmp/hml_renode_e2e.XXXXXX)"
RX_PID=""

cleanup() {
  if [ -n "${RX_PID}" ] && kill -0 "${RX_PID}" 2>/dev/null; then
    kill -TERM "${RX_PID}" 2>/dev/null || true
    sleep 0.2
    kill -KILL "${RX_PID}" 2>/dev/null || true
    wait "${RX_PID}" 2>/dev/null || true
  fi
  rm -rf "${WORK_DIR}"
}
trap cleanup EXIT INT TERM

PASSED=0
TOTAL=4
STAGE3_MODE="live-udp-loopback"

run_step() {
  local num="$1"
  local desc="$2"
  shift 2
  local log_file="${WORK_DIR}/stage_${num}.log"
  echo -n "[Stage ${num}/${TOTAL}] ${desc} ... "
  set +e
  "$@" > "${log_file}" 2>&1
  local rc=$?
  set -e
  if [ "${rc}" -eq 0 ]; then
    echo "PASSED"
    PASSED=$((PASSED + 1))
  elif [ "${rc}" -eq "${SKIP_RC}" ]; then
    echo "SKIPPED"
    cat "${log_file}"
    exit "${SKIP_RC}"
  else
    echo "FAILED (exit ${rc})"
    cat "${log_file}"
    exit 1
  fi
}

run_live_loopback_stage() {
  local port=55177
  local rx_log="${WORK_DIR}/stage_3_rx.log"
  "${PIPELINE_BIN}" --transport udp --tier cpu --port "${port}" \
    --frames 10 --expected-bytes 4096 --timeout-ms 10000 --live \
    > "${rx_log}" 2>&1 &
  RX_PID=$!

  local tries=0
  local ready=0
  while [ "${tries}" -lt 100 ]; do
    if grep -q "Listening for incoming sensor frames" "${rx_log}" 2>/dev/null; then
      ready=1
      break
    fi
    if ! kill -0 "${RX_PID}" 2>/dev/null; then
      break
    fi
    sleep 0.05
    tries=$((tries + 1))
  done

  if [ "${ready}" -ne 1 ]; then
    cat "${rx_log}" 2>/dev/null || true
    if kill -0 "${RX_PID}" 2>/dev/null; then
      kill -TERM "${RX_PID}" 2>/dev/null || true
    fi
    wait "${RX_PID}" 2>/dev/null || true
    RX_PID=""
    return 1
  fi

  local gen_rc=0
  "${GEN_BIN}" --xport udp --dest-ip 127.0.0.1 --port "${port}" --frames 10 --size 4096 --rate 200 || gen_rc=$?
  if [ "${gen_rc}" -ne 0 ]; then
    if kill -0 "${RX_PID}" 2>/dev/null; then
      kill -TERM "${RX_PID}" 2>/dev/null || true
    fi
    wait "${RX_PID}" 2>/dev/null || true
    RX_PID=""
    cat "${rx_log}" 2>/dev/null || true
    return "${gen_rc}"
  fi

  local rx_rc=0
  wait "${RX_PID}" || rx_rc=$?
  RX_PID=""
  cat "${rx_log}" 2>/dev/null || true
  return "${rx_rc}"
}

# Stage 1: Build MCU Network Firmware
run_step 1 "Cross-compiling STM32F767ZI Cortex-M7 Firmware (lwIP + MAC)" \
  "${ROOT_DIR}/renode/scripts/build_vendor_net.sh" stm32f767zi

# Stage 2: Renode Wire Packet Verification
run_step 2 "Renode Emulation: Synopsys MAC DMA -> lwIP ARP -> Emulated PHY Wire" \
  "${ROOT_DIR}/renode/scripts/run_vendor_net_smoke.sh" stm32f767zi

# Stage 3: Live Wire -> Holoscan Application Graph (+ Python DLPack when TAP is present)
tap_addrs=""
if command -v ip >/dev/null 2>&1; then
  tap_addrs="$(ip -4 addr show dev "${TAP_DEV}" 2>/dev/null || true)"
fi
case "${tap_addrs}" in
  *"inet ${TAP_HOST_IP}/"*)
    STAGE3_MODE="live-renode-tap (${TAP_DEV})"
    run_step 3 "Live Renode (${TAP_DEV}) -> holoscan_ai_pipeline --live + Python HmlDLPackReceiver" \
      "${ROOT_DIR}/renode/scripts/run_renode_tap_live_e2e.sh" --build-dir "${BUILD_DIR}" --tap "${TAP_DEV}"
    ;;
  *)
    echo "[NOTE] ${TAP_DEV} (${TAP_HOST_IP}/24) is not configured; live Renode->TAP wire stage not run."
    echo "       Enable it with: sudo ./examples/renode_soft_roce_e2e/setup_tap_soft_roce.sh --udp-only"
    STAGE3_MODE="live-udp-loopback (${TAP_DEV} absent)"
    run_step 3 "Live UDP Loopback (hml_gen -> holoscan_ai_pipeline --live -> MockInferenceOp)" \
      run_live_loopback_stage
    ;;
esac

# Stage 4: Holoscan Application Graph (Verbs RoCEv2 -> DLPack Tensor -> AI Operator)
run_step 4 "Holoscan Application Graph: Verbs RoCEv2 (RC) -> DLPack Tensor -> MockInferenceOp" \
  "${PIPELINE_BIN}" --transport verbs --qp-type rc --tier cpu --frames 20 --size 4096 --test

echo "======================================================================"
echo " Renode to Holoscan Application E2E Summary: ${PASSED}/${TOTAL} Passed"
echo "   Stage 3 wire mode: ${STAGE3_MODE}"
echo "======================================================================"
exit 0
