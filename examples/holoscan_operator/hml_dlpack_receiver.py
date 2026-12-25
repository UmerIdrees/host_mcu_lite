"""Compatibility shim for ``host_mcu_lite.dlpack``.

The canonical Python DLPack receiver implementation lives in
``python/host_mcu_lite/dlpack.py``. This module re-exports its public API and
delegates CLI execution (``--selftest`` / ``--live``) to ``host_mcu_lite.__main__``
so legacy script invocations stay in sync with the packaged module.
"""
from __future__ import annotations

import pathlib
import sys

_REPO_PYTHON = str(pathlib.Path(__file__).resolve().parents[2] / "python")
if _REPO_PYTHON not in sys.path:
    sys.path.insert(0, _REPO_PYTHON)

from host_mcu_lite.__main__ import main as _cli_main  # noqa: E402
from host_mcu_lite.dlpack import (  # noqa: E402
    HML_FLAG_END,
    HML_FLAG_START,
    HML_MAGIC_FRAME,
    HML_MAX_FRAG_PAYLOAD,
    HML_PROTO_VERSION,
    HmlDLPackReceiver,
    crc16_ccitt,
    find_bridge_library,
    selftest,
    send_hml_udp_frame,
)

__all__ = [
    "HML_FLAG_END",
    "HML_FLAG_START",
    "HML_MAGIC_FRAME",
    "HML_MAX_FRAG_PAYLOAD",
    "HML_PROTO_VERSION",
    "HmlDLPackReceiver",
    "crc16_ccitt",
    "find_bridge_library",
    "selftest",
    "send_hml_udp_frame",
]


if __name__ == "__main__":
    raise SystemExit(_cli_main())
