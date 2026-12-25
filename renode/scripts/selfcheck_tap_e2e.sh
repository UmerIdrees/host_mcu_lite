#!/usr/bin/env bash
#
# selfcheck_tap_e2e.sh -- Fail-closed integrity self-check for the live Renode
# TAP -> Host DLPack E2E bridge.
#
# Always runs on any machine (no Renode, no liblwip.a, no root, no tap0).
# Proves:
#   1. All TAP E2E scripts are executable and pass `bash -n`.
#   2. The Renode TAP bridge scripts (.resc) exist and wire CreateSwitch/CreateTap.
#   3. STM32F767ZI network firmware invariants hold (HML_FLAG_START|HML_FLAG_END
#      so hml_reasm fires EOF, and host-order dst_port to lwIP udp_sendto so port
#      5000 is not double-swapped to 34835).
#   4. Forced skip paths exit 77 (skipped, never a pass) with zero side effects.
#   5. Bad CLI arguments exit 2 (usage error, never a silent skip).

set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
RENO_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
REPO_ROOT="$(cd "${RENO_DIR}/.." && pwd)"
EXPECTED_SKIP=77
fail=0

ok()  { printf '  [ ok ] %s\n' "$*"; }
bad() { printf '  [FAIL] %s\n' "$*"; fail=1; }

state_of() {
  if [ ! -e "$1" ]; then
    printf 'absent'
    return
  fi
  find "$1" -printf '%y %s %T@ %p\n' 2>/dev/null | LC_ALL=C sort | md5sum | cut -d' ' -f1
}

printf 'Renode live TAP -> Host DLPack bridge self-check\n'

# ---- 1. scripts are executable and valid bash -------------------------------
for rel in \
    "renode/scripts/run_renode_tap_live_e2e.sh" \
    "renode/scripts/build_vendor_net.sh" \
    "renode/scripts/selfcheck_tap_e2e.sh" \
    "examples/renode_soft_roce_e2e/setup_tap_soft_roce.sh" \
    "tests/matrix/test_renode_holoscan_e2e.sh" \
    "tests/matrix/test_live_udp_pipeline.sh"; do
  p="${REPO_ROOT}/${rel}"
  if [ ! -f "${p}" ]; then
    bad "${rel} is missing"
    continue
  fi
  if [ ! -x "${p}" ]; then
    bad "${rel} is not executable"
    continue
  fi
  bn="$(mktemp)"
  if bash -n "${p}" 2>"${bn}"; then
    ok "${rel} executable, bash -n clean"
  else
    bad "${rel} fails bash -n: $(cat "${bn}")"
  fi
  rm -f "${bn}"
done

# ---- 2. Renode TAP bridge scripts (.resc) -----------------------------------
for resc in \
    "${SCRIPT_DIR}/stm32f767_tap_live.resc" \
    "${SCRIPT_DIR}/stm32f767_rxe.resc"; do
  if [ ! -s "${resc}" ]; then
    bad "${resc#${REPO_ROOT}/} is missing or empty"
    continue
  fi
  if grep -q "CreateSwitch" "${resc}" && \
     grep -q "CreateTap" "${resc}" && \
     grep -q "sysbus.ethernet" "${resc}"; then
    ok "${resc#${REPO_ROOT}/} wires sysbus.ethernet <-> CreateSwitch <-> CreateTap"
  else
    bad "${resc#${REPO_ROOT}/} missing expected switch/tap wiring"
  fi
done

# ---- 3. STM32F767ZI live-wire firmware invariants ---------------------------
DEMO_C="${RENO_DIR}/vendors/stm32f767zi/firmware/app/hml_mcu_net_demo.c"
SOCK_C="${RENO_DIR}/vendors/stm32f767zi/firmware/net/hml_sock_lwip.c"

if grep -q "HML_FLAG_START | HML_FLAG_END" "${DEMO_C}"; then
  ok "hml_mcu_net_demo.c sets HML_FLAG_START | HML_FLAG_END (required for hml_reasm EOF)"
else
  bad "hml_mcu_net_demo.c does not set HML_FLAG_START | HML_FLAG_END"
fi

if grep -q "udp_sendto(s->pcb, p, &dest, s->dest_port)" "${SOCK_C}" && \
   ! grep -q "udp_sendto(.*lwip_htons(s->dest_port)" "${SOCK_C}"; then
  ok "hml_sock_lwip.c passes host-order s->dest_port to lwIP udp_sendto (no double-htons)"
else
  bad "hml_sock_lwip.c double-swaps or mismatches dest_port in udp_sendto()"
fi

# ---- 4. forced skip paths exit 77 with zero side effects --------------------
state_before="$(state_of "${RENO_DIR}/build")"

out="$(HML_RENODE_TAP_SKIP=1 "${SCRIPT_DIR}/run_renode_tap_live_e2e.sh" 2>&1)"
rc=$?
if [ "${rc}" = "${EXPECTED_SKIP}" ]; then
  ok "run_renode_tap_live_e2e.sh exits ${rc} under HML_RENODE_TAP_SKIP=1"
else
  bad "run_renode_tap_live_e2e.sh exited ${rc} (want ${EXPECTED_SKIP}) under forced skip"
fi
if printf '%s' "${out}" | grep -qi "not a pass"; then
  ok "run_renode_tap_live_e2e.sh states explicitly that skip is not a pass"
else
  bad "run_renode_tap_live_e2e.sh skip output omits 'not a pass': ${out}"
fi

out="$(HML_RENODE_E2E_SKIP=1 "${REPO_ROOT}/tests/matrix/test_renode_holoscan_e2e.sh" 2>&1)"
rc=$?
if [ "${rc}" = "${EXPECTED_SKIP}" ]; then
  ok "test_renode_holoscan_e2e.sh exits ${rc} under HML_RENODE_E2E_SKIP=1"
else
  bad "test_renode_holoscan_e2e.sh exited ${rc} (want ${EXPECTED_SKIP}) under forced skip"
fi
if printf '%s' "${out}" | grep -qi "not a pass"; then
  ok "test_renode_holoscan_e2e.sh states explicitly that skip is not a pass"
else
  bad "test_renode_holoscan_e2e.sh skip output omits 'not a pass': ${out}"
fi

state_after="$(state_of "${RENO_DIR}/build")"
if [ "${state_before}" = "${state_after}" ]; then
  ok "forced-skip paths had zero side effects on renode/build"
else
  bad "forced-skip paths modified renode/build (before=${state_before}, after=${state_after})"
fi

# ---- 5. usage errors exit 2, never a silent skip ----------------------------
out="$("${SCRIPT_DIR}/run_renode_tap_live_e2e.sh" --nonsense 2>&1)"
rc=$?
if [ "${rc}" = "2" ]; then
  ok "run_renode_tap_live_e2e.sh rejects unknown flag with exit 2"
else
  bad "run_renode_tap_live_e2e.sh exited ${rc} on unknown flag (want 2)"
fi

out="$("${SCRIPT_DIR}/run_renode_tap_live_e2e.sh" --frames 0 2>&1)"
rc=$?
if [ "${rc}" = "2" ]; then
  ok "run_renode_tap_live_e2e.sh rejects --frames 0 with exit 2"
else
  bad "run_renode_tap_live_e2e.sh exited ${rc} on --frames 0 (want 2)"
fi

if [ "${fail}" = "0" ]; then
  ok "live Renode TAP bridge harness is intact and fails closed"
  exit 0
fi
printf '  [FAIL] Renode TAP bridge self-check failed\n' >&2
exit 1
