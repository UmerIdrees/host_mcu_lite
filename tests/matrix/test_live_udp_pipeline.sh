#!/usr/bin/env bash
#
# test_live_udp_pipeline.sh -- Live Linux UDP Socket -> hml_reasm -> DLPack E2E Test.
#
# Unlike synthetic inject_test_frame() tests, this test transmits genuine HML v1
# UDP datagrams over Linux loopback sockets (127.0.0.1) using `hml_gen --xport udp`
# and receives them through:
#   1. C++ `holoscan_ai_pipeline --transport udp --live` (4096 B multi-fragment frames)
#   2. C++ `holoscan_ai_pipeline --transport udp --live` (16 B single-fragment frames,
#      matching the STM32F767ZI Renode network firmware frame shape)
#   3. Python `python3 -m host_mcu_lite --live` (`HmlDLPackReceiver` via libhml_py_bridge.so)
#   4. Negative fail-closed timeout test: `--live --frames 1 --timeout-ms 250` with no
#      sender MUST exit non-zero.
#

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"
BUILD_DIR="${1:-${HML_BUILD_DIR:-${ROOT_DIR}/build}}"

PIPELINE_BIN="${BUILD_DIR}/examples/holoscan_ai_pipeline/holoscan_ai_pipeline"
GEN_BIN="${BUILD_DIR}/adapters/synthetic/hml_gen"
PY_BRIDGE_LIB="${BUILD_DIR}/examples/holoscan_operator/libhml_py_bridge.so"

[ -x "${PIPELINE_BIN}" ] || { echo "Missing ${PIPELINE_BIN}" >&2; exit 1; }
[ -x "${GEN_BIN}" ] || { echo "Missing ${GEN_BIN}" >&2; exit 1; }

WORK_DIR="$(mktemp -d /tmp/hml_live_udp_test.XXXXXX)"
RX_PID=""

cleanup() {
  if [ -n "${RX_PID}" ] && kill -0 "${RX_PID}" 2>/dev/null; then
    kill -TERM "${RX_PID}" 2>/dev/null || true
    wait "${RX_PID}" 2>/dev/null || true
  fi
  rm -rf "${WORK_DIR}"
}
trap cleanup EXIT INT TERM

wait_for_marker() {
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
echo "  Live UDP Socket -> hml_reasm -> Holoscan & Python DLPack E2E Test"
echo "======================================================================"

# --- Subtest 1: C++ holoscan_ai_pipeline --live (4096 B multi-fragment) ---
PORT1=55231
echo -n "[Test 1/4] Live UDP (4096 B x 10) -> holoscan_ai_pipeline --live ... "
"${PIPELINE_BIN}" --transport udp --tier cpu --port "${PORT1}" \
  --frames 10 --expected-bytes 4096 --timeout-ms 10000 --live \
  > "${WORK_DIR}/t1_rx.log" 2>&1 &
RX_PID=$!

if ! wait_for_marker "${WORK_DIR}/t1_rx.log" "Listening for incoming sensor frames" "${RX_PID}"; then
  echo "FAILED (receiver did not start)"
  cat "${WORK_DIR}/t1_rx.log" >&2
  exit 1
fi

"${GEN_BIN}" --xport udp --dest-ip 127.0.0.1 --port "${PORT1}" \
  --frames 10 --size 4096 --rate 500 > "${WORK_DIR}/t1_tx.log" 2>&1

if wait "${RX_PID}"; then
  RX_PID=""
  if grep -q "PASS (Live Network Verified)" "${WORK_DIR}/t1_rx.log"; then
    echo "PASSED"
  else
    echo "FAILED (missing PASS summary)"
    cat "${WORK_DIR}/t1_rx.log" >&2
    exit 1
  fi
else
  RX_PID=""
  echo "FAILED"
  cat "${WORK_DIR}/t1_rx.log" >&2
  exit 1
fi

# --- Subtest 2: C++ holoscan_ai_pipeline --live (16 B STM32F767ZI frame shape) ---
PORT2=55232
echo -n "[Test 2/4] Live UDP (16 B x 4) -> holoscan_ai_pipeline --live ... "
"${PIPELINE_BIN}" --transport udp --tier cpu --port "${PORT2}" \
  --frames 4 --expected-bytes 16 --timeout-ms 10000 --live \
  > "${WORK_DIR}/t2_rx.log" 2>&1 &
RX_PID=$!

if ! wait_for_marker "${WORK_DIR}/t2_rx.log" "Listening for incoming sensor frames" "${RX_PID}"; then
  echo "FAILED (receiver did not start)"
  cat "${WORK_DIR}/t2_rx.log" >&2
  exit 1
fi

"${GEN_BIN}" --xport udp --dest-ip 127.0.0.1 --port "${PORT2}" \
  --frames 4 --size 16 --rate 500 > "${WORK_DIR}/t2_tx.log" 2>&1

if wait "${RX_PID}"; then
  RX_PID=""
  echo "PASSED"
else
  RX_PID=""
  echo "FAILED"
  cat "${WORK_DIR}/t2_rx.log" >&2
  exit 1
fi

# --- Subtest 3: Python HmlDLPackReceiver --live via libhml_py_bridge.so ---
# Avoid `cmd | grep -q` under `set -o pipefail`: grep -q closes stdin on first
# match, sending SIGPIPE (141) to nm/ldd and causing the pipeline to return false.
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

PORT3=55233
if [ ! -f "${PY_BRIDGE_LIB}" ]; then
  echo "[Test 3/4] SKIPPED (libhml_py_bridge.so not built at ${PY_BRIDGE_LIB})"
elif is_asan_instrumented "${PY_BRIDGE_LIB}" && \
     case "${LD_PRELOAD:-}" in *asan*) false ;; *) true ;; esac; then
  echo "[Test 3/4] SKIPPED (ASan-instrumented libhml_py_bridge.so cannot dlopen in non-ASan python3 without LD_PRELOAD)"
else
  echo -n "[Test 3/4] Live UDP (4096 B x 5) -> Python HmlDLPackReceiver --live ... "
  PYTHONPATH="${ROOT_DIR}/python" HML_PY_BRIDGE_LIB="${PY_BRIDGE_LIB}" \
    python3 -m host_mcu_lite --live --port "${PORT3}" --frames 5 \
      --expect-bytes 4096 --timeout-ms 10000 --tier cpu \
    > "${WORK_DIR}/t3_rx.log" 2>&1 &
  RX_PID=$!

  if ! wait_for_marker "${WORK_DIR}/t3_rx.log" "READY port=${PORT3}" "${RX_PID}"; then
    echo "FAILED (Python receiver did not start)"
    cat "${WORK_DIR}/t3_rx.log" >&2
    exit 1
  fi

  "${GEN_BIN}" --xport udp --dest-ip 127.0.0.1 --port "${PORT3}" \
    --frames 5 --size 4096 --rate 500 > "${WORK_DIR}/t3_tx.log" 2>&1

  if wait "${RX_PID}"; then
    RX_PID=""
    if grep -q "\[host_mcu_lite\] PASS: frames=5" "${WORK_DIR}/t3_rx.log"; then
      echo "PASSED"
    else
      echo "FAILED (missing PASS summary)"
      cat "${WORK_DIR}/t3_rx.log" >&2
      exit 1
    fi
  else
    RX_PID=""
    echo "FAILED"
    cat "${WORK_DIR}/t3_rx.log" >&2
    exit 1
  fi
fi

# --- Subtest 4: Negative fail-closed timeout test ---
PORT4=55234
echo -n "[Test 4/4] Negative fail-closed timeout (--live with no sender must fail) ... "
set +e
"${PIPELINE_BIN}" --transport udp --tier cpu --port "${PORT4}" \
  --frames 1 --timeout-ms 250 --live > "${WORK_DIR}/t4_rx.log" 2>&1
t4_rc=$?
set -e
if [ "${t4_rc}" -ne 0 ] && grep -q "FAIL (Timeout)" "${WORK_DIR}/t4_rx.log"; then
  echo "PASSED (exited ${t4_rc} on timeout as required)"
else
  echo "FAILED (expected non-zero timeout exit, got ${t4_rc})"
  cat "${WORK_DIR}/t4_rx.log" >&2
  exit 1
fi

echo "======================================================================"
echo "  Live UDP Socket -> DLPack E2E Test: ALL CHECKS PASSED"
echo "======================================================================"
exit 0
