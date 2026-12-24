"""Host MCU Lite (hml) — Zero-copy MCU-to-GPU DLPack receiver for Python."""
from __future__ import annotations

from .dlpack import (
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

__version__ = "0.2.0"

__all__ = [
    "__version__",
    "HML_MAGIC_FRAME",
    "HML_PROTO_VERSION",
    "HML_FLAG_START",
    "HML_FLAG_END",
    "HML_MAX_FRAG_PAYLOAD",
    "HmlDLPackReceiver",
    "crc16_ccitt",
    "find_bridge_library",
    "send_hml_udp_frame",
    "selftest",
]
