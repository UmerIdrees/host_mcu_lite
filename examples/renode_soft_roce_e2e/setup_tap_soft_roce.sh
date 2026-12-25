#!/usr/bin/env bash
#
# setup_tap_soft_roce.sh -- Configure Linux Kernel Soft-RoCE (rxe0) over TAP interface.
#
# This script sets up a Linux TAP interface (tap0) with IP 10.0.0.2/24 and binds
# the kernel rdma_rxe driver (rxe0) to it, allowing Renode MCU emulations to send
# real RoCEv2 datagrams directly into the Linux kernel libibverbs subsystem.
#
# Usage:
#   sudo ./setup_tap_soft_roce.sh              # tap0 (10.0.0.2/24) + rxe0 (Soft-RoCE)
#   sudo ./setup_tap_soft_roce.sh --udp-only   # tap0 (10.0.0.2/24) only (no rdma_rxe needed)
#   sudo ./setup_tap_soft_roce.sh --teardown   # remove rxe0 and tap0
#

set -euo pipefail

TAP_DEV="${HML_TAP_DEV:-tap0}"
RXE_DEV="${HML_RXE_DEV:-rxe0}"
HOST_IP="${HML_TAP_HOST_IP:-10.0.0.2/24}"
UDP_ONLY=0

case "${1:-}" in
  -h|--help)
    cat <<EOF
Usage: sudo $0 [--udp-only | --teardown]
  (default)    Create ${TAP_DEV} (${HOST_IP}) and bind kernel Soft-RoCE (${RXE_DEV})
  --udp-only   Create ${TAP_DEV} (${HOST_IP}) only, for live Renode T0 UDP -> Host E2E
  --teardown   Remove ${RXE_DEV} (if present) and ${TAP_DEV}
EOF
    exit 0
    ;;
  --udp-only)
    UDP_ONLY=1
    ;;
  --teardown|-d)
    ;;
  "")
    ;;
  *)
    echo "Unknown option: $1 (use --help)" >&2
    exit 2
    ;;
esac

if [ "$(id -u)" -ne 0 ]; then
  echo "Error: This script requires root privileges. Please run with sudo." >&2
  exit 1
fi

teardown() {
  echo "[Teardown] Removing Soft-RoCE device ${RXE_DEV} and TAP interface ${TAP_DEV}..."
  if command -v rdma >/dev/null 2>&1 && rdma link show "${RXE_DEV}" >/dev/null 2>&1; then
    rdma link del "${RXE_DEV}" || true
    echo "  - Removed rdma link ${RXE_DEV}"
  fi
  if ip link show "${TAP_DEV}" >/dev/null 2>&1; then
    ip link del "${TAP_DEV}" || true
    echo "  - Removed network interface ${TAP_DEV}"
  fi
  echo "[Teardown] Complete."
}

if [ "${1:-}" = "--teardown" ] || [ "${1:-}" = "-d" ]; then
  teardown
  exit 0
fi

echo "======================================================================"
if [ "${UDP_ONLY}" -eq 1 ]; then
  echo " Setting up Linux TAP (${TAP_DEV}, ${HOST_IP}) for live Renode UDP E2E"
else
  echo " Setting up Linux Kernel Soft-RoCE (${RXE_DEV}) over TAP (${TAP_DEV})"
fi
echo "======================================================================"

# Clean up any stale configuration first
teardown >/dev/null 2>&1 || true

# 1. Create the TAP interface with ownership assigned to the calling user
echo "[1/3] Creating TAP interface ${TAP_DEV} (user: ${SUDO_USER:-$USER})..."
ip tuntap add mode tap dev "${TAP_DEV}" user "${SUDO_USER:-$USER}"
ip addr add "${HOST_IP}" dev "${TAP_DEV}"
ip link set "${TAP_DEV}" up

if [ "${UDP_ONLY}" -eq 1 ]; then
  echo "[2/3] Skipping rdma_rxe (--udp-only mode)."
  echo "[3/3] Verifying TAP interface..."
  ip -4 addr show dev "${TAP_DEV}"
  echo "======================================================================"
  echo " TAP interface is READY for live Renode T0 UDP -> Host E2E!"
  echo "   Interface: ${TAP_DEV} (${HOST_IP})"
  echo "   Run next : ./renode/scripts/run_renode_tap_live_e2e.sh"
  echo "   To remove: sudo $0 --teardown"
  echo "======================================================================"
  exit 0
fi

# 2. Load the kernel Soft-RoCE module and bind rxe0
echo "[2/3] Loading rdma_rxe and binding ${RXE_DEV} to ${TAP_DEV}..."
modprobe rdma_rxe || {
  echo "Error: Failed to load rdma_rxe module. Ensure linux-modules-extra is installed (or use --udp-only)." >&2
  exit 1
}
rdma link add "${RXE_DEV}" type rxe netdev "${TAP_DEV}"

# 3. Verification
echo "[3/3] Verifying Soft-RoCE device status..."
if command -v ibv_devinfo >/dev/null 2>&1; then
  ibv_devinfo -d "${RXE_DEV}" | grep -E "hca_id|transport|state|link_layer" || true
else
  rdma dev show "${RXE_DEV}"
  rdma link show
fi

echo "======================================================================"
echo " Soft-RoCE is READY!"
echo "   Device   : ${RXE_DEV}"
echo "   Interface: ${TAP_DEV} (${HOST_IP})"
echo "   To remove: sudo $0 --teardown"
echo "======================================================================"
