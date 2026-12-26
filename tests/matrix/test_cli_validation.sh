#!/usr/bin/env bash
#
# test_cli_validation.sh -- Negative CLI validation regression suite.
#
# Ensures all control, bridge, adapter, and example CLIs reject malformed,
# out-of-range, negative, or missing-value arguments with exit code 2 instead
# of silently truncating or accepting garbage via strtoul()/atoi().
# Also verifies host/soft_roce/check_env.sh discovers hml_gen_roce in standard
# CMake build directories.
#

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"
BUILD_DIR="${1:-${HML_BUILD_DIR:-${ROOT_DIR}/build}}"

CTRL_DEV="${BUILD_DIR}/src/control/hml_ctrl_device"
CTRL_HOST="${BUILD_DIR}/src/control/hml_ctrl_host"
BRIDGE_DEMO="${BUILD_DIR}/src/bridge/hml_bridge_demo"
HML_GEN="${BUILD_DIR}/adapters/synthetic/hml_gen"
FILESTREAM="${BUILD_DIR}/adapters/filestream/hml_filestream"
AI_INGEST="${BUILD_DIR}/examples/holoscan_ai_ingest/hml_ai_ingest_demo"
CHECK_ENV="${ROOT_DIR}/host/soft_roce/check_env.sh"

for bin in "${CTRL_DEV}" "${CTRL_HOST}" "${BRIDGE_DEMO}" "${HML_GEN}" "${FILESTREAM}" "${AI_INGEST}"; do
  if [ ! -x "${bin}" ]; then
    echo "FAIL: missing executable ${bin}" >&2
    exit 1
  fi
done

PASS=0
FAIL=0

expect_exit2() {
  local label="$1"
  shift
  local rc=0
  "$@" >/dev/null 2>&1 || rc=$?
  if [ "${rc}" -eq 2 ]; then
    PASS=$((PASS + 1))
  else
    echo "FAIL: ${label} exited ${rc} (expected 2)" >&2
    FAIL=$((FAIL + 1))
  fi
}

# hml_ctrl_device
expect_exit2 "hml_ctrl_device --ctrl-port abc"      "${CTRL_DEV}" --ctrl-port abc
expect_exit2 "hml_ctrl_device --ctrl-port 0"        "${CTRL_DEV}" --ctrl-port 0
expect_exit2 "hml_ctrl_device --ctrl-port 70000"    "${CTRL_DEV}" --ctrl-port 70000
expect_exit2 "hml_ctrl_device --ctrl-port -1"       "${CTRL_DEV}" --ctrl-port -1
expect_exit2 "hml_ctrl_device --qp-type invalid"    "${CTRL_DEV}" --qp-type invalid
expect_exit2 "hml_ctrl_device --data-port missing"  "${CTRL_DEV}" --data-port

# hml_ctrl_host
expect_exit2 "hml_ctrl_host --ctrl-port abc"        "${CTRL_HOST}" --ctrl-port abc
expect_exit2 "hml_ctrl_host --ctrl-port 70000"      "${CTRL_HOST}" --ctrl-port 70000
expect_exit2 "hml_ctrl_host --window-len 70000"     "${CTRL_HOST}" --window-len 70000
expect_exit2 "hml_ctrl_host --rx-ms -5"             "${CTRL_HOST}" --rx-ms -5
expect_exit2 "hml_ctrl_host --remote-addr -1"       "${CTRL_HOST}" --remote-addr -1
expect_exit2 "hml_ctrl_host --data-port missing"    "${CTRL_HOST}" --data-port

# hml_bridge_demo
expect_exit2 "hml_bridge_demo --ctrl-port abc"      "${BRIDGE_DEMO}" --ctrl-port abc
expect_exit2 "hml_bridge_demo --ctrl-port 0"        "${BRIDGE_DEMO}" --ctrl-port 0
expect_exit2 "hml_bridge_demo --data-port 70000"    "${BRIDGE_DEMO}" --data-port 70000
expect_exit2 "hml_bridge_demo --frames -1"          "${BRIDGE_DEMO}" --frames -1
expect_exit2 "hml_bridge_demo --pace-us abc"        "${BRIDGE_DEMO}" --pace-us abc

# hml_gen
expect_exit2 "hml_gen --dest-ip spaced"             "${HML_GEN}" --dest-ip "1. 2.3.4"
expect_exit2 "hml_gen --port 0"                     "${HML_GEN}" --port 0
expect_exit2 "hml_gen --port -1"                    "${HML_GEN}" --port -1
expect_exit2 "hml_gen --dest-ip missing"            "${HML_GEN}" --dest-ip

# hml_filestream
expect_exit2 "hml_filestream send --host spaced"    "${FILESTREAM}" send /dev/null --host "1. 2.3.4"
expect_exit2 "hml_filestream listen --port 70000"   "${FILESTREAM}" listen /dev/null --port 70000
expect_exit2 "hml_filestream send --port missing"   "${FILESTREAM}" send /dev/null --port

# hml_ai_ingest_demo
expect_exit2 "hml_ai_ingest_demo --port 0"          "${AI_INGEST}" --port 0
expect_exit2 "hml_ai_ingest_demo --port abc"        "${AI_INGEST}" --port abc
expect_exit2 "hml_ai_ingest_demo --port 70000"      "${AI_INGEST}" --port 70000
expect_exit2 "hml_ai_ingest_demo --frames -1"       "${AI_INGEST}" --frames -1
expect_exit2 "hml_ai_ingest_demo --unknown-flag"    "${AI_INGEST}" --unknown-flag
expect_exit2 "hml_ai_ingest_demo --port missing"    "${AI_INGEST}" --port

# Verify check_env.sh finds hml_gen_roce in standard CMake build layout
if [ -x "${BUILD_DIR}/host/roce_gen/hml_gen_roce" ]; then
  env_out=""
  env_rc=0
  env_out="$(HML_BUILD_DIR="${BUILD_DIR}" "${CHECK_ENV}" 2>&1)" || env_rc=$?
  if [ "${env_rc}" -ne 0 ] && [ "${env_rc}" -ne 77 ]; then
    echo "FAIL: check_env.sh exited unexpected ${env_rc}" >&2
    FAIL=$((FAIL + 1))
  elif printf '%s\n' "${env_out}" | grep -q '\[ ok \] hml_gen_roce'; then
    PASS=$((PASS + 1))
  else
    echo "FAIL: check_env.sh did not detect hml_gen_roce under ${BUILD_DIR}" >&2
    FAIL=$((FAIL + 1))
  fi
fi

echo "CLI validation summary: ${PASS} passed, ${FAIL} failed"
[ "${FAIL}" -eq 0 ]
