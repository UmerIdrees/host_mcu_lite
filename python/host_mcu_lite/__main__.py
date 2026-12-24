"""CLI entrypoint for `python -m host_mcu_lite` / `hml-dlpack-selftest`."""
from __future__ import annotations

import sys

from .dlpack import selftest


def main() -> int:
    if len(sys.argv) <= 1 or "--selftest" in sys.argv:
        return selftest()
    print("Usage: hml-dlpack-selftest [--selftest]")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
