"""CLI entrypoint for `python -m host_mcu_lite` / `hml-dlpack-selftest`."""
from __future__ import annotations

import argparse
import sys
import time

from .dlpack import HmlDLPackReceiver, selftest


def _run_live(args: argparse.Namespace) -> int:
    if args.frames < 0:
        print(f"[host_mcu_lite] ERROR: --frames must be >= 0, got {args.frames}", file=sys.stderr)
        return 2
    if args.timeout_ms < 0:
        print(
            f"[host_mcu_lite] ERROR: --timeout-ms must be >= 0, got {args.timeout_ms}",
            file=sys.stderr,
        )
        return 2
    if args.expect_bytes < 0:
        print(
            f"[host_mcu_lite] ERROR: --expect-bytes must be >= 0, got {args.expect_bytes}",
            file=sys.stderr,
        )
        return 2
    try:
        expect_prefix = bytes.fromhex(args.expect_hex) if args.expect_hex else b""
    except ValueError as exc:
        print(f"[host_mcu_lite] ERROR: invalid --expect-hex: {exc}", file=sys.stderr)
        return 2

    tier = args.tier
    if tier == "auto":
        try:
            import torch  # type: ignore  # noqa: F401
        except ImportError:
            tier = "cpu"

    try:
        rx_ctx = HmlDLPackReceiver(
            port=args.port,
            max_frame_bytes=args.max_frame_bytes,
            tier=tier,
            lib_path=args.lib_path or None,
        )
    except ValueError as exc:
        print(f"[host_mcu_lite] ERROR: {exc}", file=sys.stderr)
        return 2

    with rx_ctx as rx:
        print(
            f"[host_mcu_lite] READY port={args.port} active_tier={rx.active_tier} "
            f"is_cuda={rx.is_cuda} target_frames={args.frames}",
            flush=True,
        )
        t0 = time.monotonic()
        deadline = (t0 + args.timeout_ms / 1000.0) if args.timeout_ms > 0 else None
        received = 0
        mismatches = 0

        while args.frames <= 0 or received < args.frames:
            poll_ms = 200
            if deadline is not None:
                rem_ms = int((deadline - time.monotonic()) * 1000.0)
                if rem_ms <= 0:
                    if args.frames <= 0:
                        break
                    print(
                        f"[host_mcu_lite] FAIL timeout after {args.timeout_ms} ms "
                        f"({received}/{args.frames} frames)",
                        file=sys.stderr,
                        flush=True,
                    )
                    return 1
                poll_ms = max(1, min(poll_ms, rem_ms))

            res = rx.poll_bytes_and_device(timeout_ms=poll_ms)
            if res is None:
                continue
            payload, dev = res
            dev_label = "kDLCUDA" if dev[0] == 2 else ("kDLCPU" if dev[0] == 1 else f"dev{dev[0]}")
            if args.expect_bytes > 0 and len(payload) != args.expect_bytes:
                print(
                    f"[host_mcu_lite] ERROR frame #{received}: expected {args.expect_bytes} B, "
                    f"got {len(payload)} B",
                    file=sys.stderr,
                    flush=True,
                )
                mismatches += 1
            if expect_prefix and not payload.startswith(expect_prefix):
                print(
                    f"[host_mcu_lite] ERROR frame #{received}: prefix mismatch "
                    f"(got {payload[:len(expect_prefix)].hex()}, want {expect_prefix.hex()})",
                    file=sys.stderr,
                    flush=True,
                )
                mismatches += 1
            print(
                f"[host_mcu_lite] frame={received} bytes={len(payload)} "
                f"device={dev_label}:{dev[1]} head={payload[:4].hex()}",
                flush=True,
            )
            received += 1

        st = rx.stats()
        elapsed_ms = (time.monotonic() - t0) * 1000.0
        ok = (st["errors"] == 0) and (mismatches == 0) and (args.frames <= 0 or received >= args.frames)
        status = "PASS" if ok else "FAIL"
        print(
            f"[host_mcu_lite] {status}: frames={st['frames']} bytes={st['bytes']} "
            f"errors={st['errors'] + mismatches} active_tier={rx.active_tier} "
            f"elapsed_ms={elapsed_ms:.1f}",
            flush=True,
        )
        return 0 if ok else 1


def main() -> int:
    parser = argparse.ArgumentParser(
        prog="python3 -m host_mcu_lite",
        description="Host MCU Lite (hml) zero-copy DLPack receiver & self-test CLI",
    )
    parser.add_argument("--selftest", action="store_true", help="Run loopback DLPack self-test (default)")
    parser.add_argument("--live", action="store_true", help="Receive live HML UDP frames as DLPack tensors")
    parser.add_argument("--port", type=int, default=55101, help="UDP port to bind in --live mode (default: 55101)")
    parser.add_argument("--frames", type=int, default=1, help="Frames to receive in --live mode (0 = unlimited)")
    parser.add_argument("--timeout-ms", type=int, default=10000, help="Overall deadline in ms for --live mode")
    parser.add_argument(
        "--tier",
        choices=("auto", "cpu", "gpu_indirect", "gpu_direct"),
        default="auto",
        help="Target memory tier (default: auto)",
    )
    parser.add_argument("--max-frame-bytes", type=int, default=65536, help="Max reassembly frame size")
    parser.add_argument("--expect-bytes", type=int, default=0, help="Assert exact received byte count per frame")
    parser.add_argument("--expect-hex", default="", help="Assert received payload starts with this hex prefix")
    parser.add_argument("--lib-path", default="", help="Explicit path to libhml_py_bridge.so")
    args = parser.parse_args()

    if args.live:
        return _run_live(args)
    return selftest()


if __name__ == "__main__":
    raise SystemExit(main())
