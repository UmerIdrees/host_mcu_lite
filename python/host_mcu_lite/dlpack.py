"""Zero-dependency Python DLPack bridge for Host MCU Lite (hml).

Loads ``libhml_py_bridge.so`` via ``ctypes`` and wraps each received HML UDP
frame's ``DLManagedTensor*`` into a standard ``PyCapsule("dltensor")`` for
zero-copy ingestion into PyTorch (CUDA VRAM or CPU) or NumPy.

Also provides ``send_hml_udp_frame()``, a minimal pure-Python implementation of
the HML v1 T0 wire format (big-endian 28-byte header + dual CRC-16/CCITT) for
testing and notebooks.
"""
from __future__ import annotations

import ctypes
import os
import pathlib
import socket
import struct
import time
from typing import Optional, Tuple

HML_MAGIC_FRAME = 0x484D4C31  # "HML1"
HML_PROTO_VERSION = 1
HML_FLAG_START = 0x01
HML_FLAG_END = 0x02
HML_MAX_FRAG_PAYLOAD = 1428
HML_MAX_FRAME_SIZE = 1 << 20  # 1 MiB (matches include/hml/hml_protocol.h)

_TIER_MAP = {"auto": 0, "cpu": 1, "gpu_indirect": 2, "gpu_direct": 3}
_TIER_NAMES = {0: "unknown", 1: "cpu", 2: "gpu_indirect", 3: "gpu_direct"}

# CRITICAL: PyCapsule_Destructor runs during capsule_dealloc when ob_refcnt == 0.
# The callback argument MUST be c_void_p (raw PyObject*), NEVER py_object,
# otherwise ctypes would Py_INCREF/Py_DECREF the dying capsule and trigger a
# recursive deallocation / double-free.
# Clone a private PyDLL handle so mutating argtypes/restype cannot collide
# with other libraries (e.g. PyTorch) sharing the global ctypes.pythonapi singleton.
_PYAPI = ctypes.PyDLL(ctypes.pythonapi._name, handle=ctypes.pythonapi._handle)
_PyCapsule_Destructor = ctypes.CFUNCTYPE(None, ctypes.c_void_p)
_PyCapsule_New = _PYAPI.PyCapsule_New
_PyCapsule_New.restype = ctypes.py_object
_PyCapsule_New.argtypes = [ctypes.c_void_p, ctypes.c_char_p, _PyCapsule_Destructor]

_PyCapsule_IsValid = _PYAPI.PyCapsule_IsValid
_PyCapsule_IsValid.restype = ctypes.c_int
_PyCapsule_IsValid.argtypes = [ctypes.c_void_p, ctypes.c_char_p]

_PyCapsule_GetPointer = _PYAPI.PyCapsule_GetPointer
_PyCapsule_GetPointer.restype = ctypes.c_void_p
_PyCapsule_GetPointer.argtypes = [ctypes.c_void_p, ctypes.c_char_p]

# Pin ctypes destructor trampolines for the process lifetime so capsules
# surviving past HmlDLPackReceiver.close() still have a valid C callback.
_PINNED_DESTRUCTORS: dict = {}


class _DLDevice(ctypes.Structure):
    _fields_ = [("device_type", ctypes.c_int32), ("device_id", ctypes.c_int32)]


class _DLDataType(ctypes.Structure):
    _fields_ = [("code", ctypes.c_uint8), ("bits", ctypes.c_uint8), ("lanes", ctypes.c_uint16)]


class _DLTensor(ctypes.Structure):
    _fields_ = [
        ("data", ctypes.c_void_p),
        ("device", _DLDevice),
        ("ndim", ctypes.c_int32),
        ("dtype", _DLDataType),
        ("shape", ctypes.POINTER(ctypes.c_int64)),
        ("strides", ctypes.POINTER(ctypes.c_int64)),
        ("byte_offset", ctypes.c_uint64),
    ]


class _DLPackTensor:
    """Python Array API / DLPack protocol wrapper around a PyCapsule('dltensor')."""

    def __init__(self, capsule: object, device_type: int, device_id: int) -> None:
        self._capsule = capsule
        self._device = (device_type, device_id)

    def __dlpack__(
        self,
        *,
        stream: Optional[int] = None,
        max_version: Optional[Tuple[int, int]] = None,
        dl_device: Optional[Tuple[int, int]] = None,
        copy: Optional[bool] = None,
    ) -> object:
        del stream, max_version  # HmlReceiverEngine synchronizes CUDA stream before handoff
        if dl_device is not None and dl_device != self._device:
            raise BufferError(f"Requested dl_device {dl_device} does not match {self._device}")
        if copy is True:
            raise BufferError("Zero-copy DLPack producer does not allocate copies")
        if self._capsule is None or not _PyCapsule_IsValid(id(self._capsule), b"dltensor"):
            raise RuntimeError("DLPack capsule has already been consumed")
        cap = self._capsule
        self._capsule = None
        return cap

    def __dlpack_device__(self) -> Tuple[int, int]:
        return self._device


def crc16_ccitt(data: bytes) -> int:
    """CRC-16/CCITT (poly 0x1021, init 0xFFFF, no final xor) matching hml_crc16()."""
    crc = 0xFFFF
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            if crc & 0x8000:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF
    return crc


def _torch_tensor_to_bytes(tensor) -> bytes:
    """Convert a PyTorch tensor to host bytes without requiring NumPy."""
    t_cpu = tensor.detach().cpu().contiguous()
    try:
        return t_cpu.numpy().tobytes()
    except (ImportError, RuntimeError):
        nbytes = t_cpu.numel() * t_cpu.element_size()
        return ctypes.string_at(t_cpu.data_ptr(), nbytes) if nbytes > 0 else b""


def send_hml_udp_frame(
    sock: socket.socket,
    dest: Tuple[str, int],
    payload: bytes,
    stream_id: int = 1,
    seq_start: int = 0,
    ts_us: Optional[int] = None,
) -> int:
    """Fragment ``payload`` into HML v1 T0 UDP datagrams and send them.

    Returns the next sequence number after the emitted fragments.
    """
    if isinstance(stream_id, bool) or not isinstance(stream_id, int) or not (0 <= stream_id <= 0xFFFF):
        raise ValueError(f"stream_id must be in 0..65535, got {stream_id!r}")
    if ts_us is None:
        ts_us = time.monotonic_ns() // 1000
    n = len(payload)
    num_frags = 1 if n == 0 else (n + HML_MAX_FRAG_PAYLOAD - 1) // HML_MAX_FRAG_PAYLOAD
    if num_frags > 0x10000:
        raise ValueError(
            f"payload of {n} bytes requires {num_frags} fragments, exceeding 16-bit frag_idx limit (65536)"
        )
    seq = seq_start
    frag_idx = 0
    off = 0
    while off < n or (n == 0 and frag_idx == 0):
        chunk = payload[off : off + HML_MAX_FRAG_PAYLOAD]
        clen = len(chunk)
        flags = 0
        if off == 0:
            flags |= HML_FLAG_START
        if off + clen >= n:
            flags |= HML_FLAG_END
        hdr_wo_crc = struct.pack(
            ">IBBHIHHQH",
            HML_MAGIC_FRAME,
            HML_PROTO_VERSION,
            flags,
            stream_id,
            seq & 0xFFFFFFFF,
            frag_idx,
            0,  # frag_cnt = 0 (EOF-delimited)
            ts_us & 0xFFFFFFFFFFFFFFFF,
            clen,
        )
        hdr_crc = crc16_ccitt(hdr_wo_crc)
        pay_crc = crc16_ccitt(chunk)
        dgram = hdr_wo_crc + struct.pack(">H", hdr_crc) + chunk + struct.pack(">H", pay_crc)
        sock.sendto(dgram, dest)
        seq += 1
        frag_idx += 1
        off += clen
        if n == 0:
            break
    return seq


def find_bridge_library() -> str:
    """Locate ``libhml_py_bridge.so`` from env, installed wheel, or local CMake build."""
    env_override = os.environ.get("HML_PY_BRIDGE_LIB")
    if env_override:
        p = pathlib.Path(env_override)
        if p.exists():
            return str(p.resolve())

    pkg_dir = pathlib.Path(__file__).resolve().parent
    candidates = [
        pkg_dir / "_lib" / "libhml_py_bridge.so",
        pathlib.Path("build/examples/holoscan_operator/libhml_py_bridge.so"),
    ]
    if len(pkg_dir.parents) >= 2:
        repo = pkg_dir.parents[1]
        candidates.append(repo / "build" / "examples" / "holoscan_operator" / "libhml_py_bridge.so")

    for c in candidates:
        if c.exists():
            return str(c.resolve())

    raise FileNotFoundError(
        "libhml_py_bridge.so not found; install via `pip install .`, set "
        "HML_PY_BRIDGE_LIB, or build with `cmake -S . -B build && cmake --build build -j`"
    )


class HmlDLPackReceiver:
    """Receives live HML UDP sensor frames as zero-copy DLPack tensors (CPU or CUDA)."""

    def __init__(
        self,
        port: int = 55101,
        max_frame_bytes: int = 65536,
        tier: str = "auto",
        lib_path: Optional[str] = None,
    ) -> None:
        if isinstance(port, bool) or not isinstance(port, int) or not (1 <= port <= 65535):
            raise ValueError(f"port must be an int in 1..65535, got {port!r}")
        if (
            isinstance(max_frame_bytes, bool)
            or not isinstance(max_frame_bytes, int)
            or not (1 <= max_frame_bytes <= HML_MAX_FRAME_SIZE)
        ):
            raise ValueError(
                f"max_frame_bytes must be an int in 1..{HML_MAX_FRAME_SIZE}, got {max_frame_bytes!r}"
            )
        if tier not in _TIER_MAP:
            raise ValueError(f"unknown tier {tier!r}; expected one of {tuple(_TIER_MAP)}")

        resolved_lib = str(pathlib.Path(lib_path or find_bridge_library()).resolve())
        self._lib = ctypes.CDLL(resolved_lib)
        self._lib.hml_py_open.argtypes = [ctypes.c_uint16, ctypes.c_size_t, ctypes.c_int]
        self._lib.hml_py_open.restype = ctypes.c_void_p
        self._lib.hml_py_poll_dlpack.argtypes = [ctypes.c_void_p, ctypes.c_int]
        self._lib.hml_py_poll_dlpack.restype = ctypes.c_void_p
        self._lib.hml_py_release_dlpack.argtypes = [ctypes.c_void_p]
        self._lib.hml_py_release_dlpack.restype = None
        self._lib.hml_py_active_tier.argtypes = [ctypes.c_void_p]
        self._lib.hml_py_active_tier.restype = ctypes.c_int
        self._lib.hml_py_is_cuda.argtypes = [ctypes.c_void_p]
        self._lib.hml_py_is_cuda.restype = ctypes.c_int
        self._lib.hml_py_get_stats.argtypes = [
            ctypes.c_void_p,
            ctypes.POINTER(ctypes.c_uint64),
            ctypes.POINTER(ctypes.c_uint64),
            ctypes.POINTER(ctypes.c_uint64),
            ctypes.POINTER(ctypes.c_double),
        ]
        self._lib.hml_py_get_stats.restype = None
        self._lib.hml_py_close.argtypes = [ctypes.c_void_p]
        self._lib.hml_py_close.restype = None

        if resolved_lib not in _PINNED_DESTRUCTORS:
            release_fn = self._lib.hml_py_release_dlpack

            @_PyCapsule_Destructor
            def _capsule_destructor(cap_ptr: int) -> None:
                if cap_ptr and _PyCapsule_IsValid(cap_ptr, b"dltensor"):
                    ptr = _PyCapsule_GetPointer(cap_ptr, b"dltensor")
                    if ptr:
                        release_fn(ptr)

            _PINNED_DESTRUCTORS[resolved_lib] = (self._lib, _capsule_destructor)

        self._destructor = _PINNED_DESTRUCTORS[resolved_lib][1]

        tier_id = _TIER_MAP[tier]
        self._handle = self._lib.hml_py_open(port, max_frame_bytes, tier_id)
        if not self._handle:
            raise RuntimeError(f"hml_py_open failed on UDP port {port}")

    def _require_open(self) -> int:
        if not getattr(self, "_handle", None):
            raise RuntimeError("HmlDLPackReceiver is closed")
        return self._handle

    @property
    def active_tier(self) -> str:
        return _TIER_NAMES.get(self._lib.hml_py_active_tier(self._require_open()), "unknown")

    @property
    def is_cuda(self) -> bool:
        return bool(self._lib.hml_py_is_cuda(self._require_open()))

    def stats(self) -> dict:
        h = self._require_open()
        frames = ctypes.c_uint64(0)
        nbytes = ctypes.c_uint64(0)
        errors = ctypes.c_uint64(0)
        lat = ctypes.c_double(0.0)
        self._lib.hml_py_get_stats(
            h,
            ctypes.byref(frames),
            ctypes.byref(nbytes),
            ctypes.byref(errors),
            ctypes.byref(lat),
        )
        return {
            "frames": frames.value,
            "bytes": nbytes.value,
            "errors": errors.value,
            "last_latency_us": lat.value,
        }

    def poll_capsule(self, timeout_ms: int = 500) -> Optional[object]:
        """Poll for one assembled HML frame and return a raw DLPack PyCapsule('dltensor')."""
        ptr = self._lib.hml_py_poll_dlpack(self._require_open(), timeout_ms)
        if not ptr:
            return None
        try:
            return _PyCapsule_New(ptr, b"dltensor", self._destructor)
        except BaseException:
            self._lib.hml_py_release_dlpack(ptr)
            raise

    def poll_dlpack(self, timeout_ms: int = 500) -> Optional[_DLPackTensor]:
        """Poll for one assembled HML frame and return a DLPack protocol object (__dlpack__)."""
        ptr = self._lib.hml_py_poll_dlpack(self._require_open(), timeout_ms)
        if not ptr:
            return None
        try:
            dlt = _DLTensor.from_address(ptr)
            dev_type = int(dlt.device.device_type)
            dev_id = int(dlt.device.device_id)
            cap = _PyCapsule_New(ptr, b"dltensor", self._destructor)
            return _DLPackTensor(cap, dev_type, dev_id)
        except BaseException:
            self._lib.hml_py_release_dlpack(ptr)
            raise

    def poll_torch(self, timeout_ms: int = 500, copy: bool = False):
        """Poll for one frame and return a zero-copy ``torch.Tensor`` (uint8 on CUDA or CPU)."""
        import torch

        dl_obj = self.poll_dlpack(timeout_ms)
        if dl_obj is None:
            return None
        t = torch.from_dlpack(dl_obj)
        return t.clone() if copy else t

    def poll_numpy(self, timeout_ms: int = 500, copy: bool = True):
        """Poll for one CPU frame and return a NumPy uint8 1D array via DLPack."""
        import numpy as np

        dl_obj = self.poll_dlpack(timeout_ms)
        if dl_obj is None:
            return None
        arr = np.from_dlpack(dl_obj)
        return arr.copy() if copy else arr

    def poll_bytes_and_device(self, timeout_ms: int = 500) -> Optional[Tuple[bytes, Tuple[int, int]]]:
        """Poll one DLPack frame using PyTorch, NumPy, or raw DLPack capsule inspection.

        Works on CUDA (kDLCUDA via PyTorch) or CPU (kDLCPU with zero third-party deps).
        """
        try:
            import torch  # type: ignore

            dl_obj = self.poll_dlpack(timeout_ms)
            if dl_obj is None:
                return None
            dev = dl_obj.__dlpack_device__()
            t = torch.from_dlpack(dl_obj)
            return _torch_tensor_to_bytes(t), dev
        except ImportError:
            pass

        try:
            import numpy as np  # type: ignore

            dl_obj = self.poll_dlpack(timeout_ms)
            if dl_obj is None:
                return None
            dev = dl_obj.__dlpack_device__()
            if dev[0] == 2:
                raise RuntimeError("PyTorch is required to copy kDLCUDA tensors to host bytes")
            arr = np.from_dlpack(dl_obj)
            return arr.tobytes(), dev
        except ImportError:
            pass

        ptr = self._lib.hml_py_poll_dlpack(self._require_open(), timeout_ms)
        if not ptr:
            return None
        try:
            dlt = _DLTensor.from_address(ptr)
            dev = (int(dlt.device.device_type), int(dlt.device.device_id))
            if dev[0] == 2:
                raise RuntimeError("PyTorch is required to copy kDLCUDA tensors to host bytes")
            nbytes = int(dlt.shape[0]) if dlt.ndim > 0 and dlt.shape else 0
            if dev[0] == 1 and dlt.data and nbytes > 0:
                raw = ctypes.string_at(dlt.data, nbytes)
            else:
                raw = b""
            return raw, dev
        finally:
            self._lib.hml_py_release_dlpack(ptr)

    def close(self) -> None:
        if getattr(self, "_handle", None):
            self._lib.hml_py_close(self._handle)
            self._handle = None

    def __enter__(self) -> "HmlDLPackReceiver":
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        self.close()


def selftest() -> int:
    import gc

    # Verify strict argument validation (fail fast on invalid port/size/tier).
    for bad_kwargs in (
        {"port": 0},
        {"port": -1},
        {"port": 70000},
        {"max_frame_bytes": 0},
        {"max_frame_bytes": -16},
        {"max_frame_bytes": HML_MAX_FRAME_SIZE + 1},
        {"tier": "bogus_tier"},
    ):
        try:
            HmlDLPackReceiver(**bad_kwargs)
            raise AssertionError(f"expected ValueError for {bad_kwargs!r}")
        except ValueError:
            pass

    # Verify send_hml_udp_frame validates stream_id and 16-bit frag_idx limit before sending.
    class _BigPayload:
        def __len__(self) -> int:
            return 0x10001 * HML_MAX_FRAG_PAYLOAD

    for bad_send in (
        {"payload": b"ok", "stream_id": 0x10000},
        {"payload": b"ok", "stream_id": -1},
        {"payload": _BigPayload(), "stream_id": 1},
    ):
        try:
            send_hml_udp_frame(None, ("127.0.0.1", 1), **bad_send)  # type: ignore[arg-type]
            raise AssertionError(f"expected ValueError for send_hml_udp_frame({bad_send!r})")
        except ValueError:
            pass

    port = 55211
    frame_bytes = 4096
    tx_payload = bytes((i * 19 + 3) & 0xFF for i in range(frame_bytes))

    try:
        import torch  # type: ignore  # noqa: F401

        has_torch = True
    except ImportError:
        has_torch = False

    tier = "auto" if has_torch else "cpu"
    with HmlDLPackReceiver(port=port, max_frame_bytes=65536, tier=tier) as rx:
        print(f"[host_mcu_lite] active_tier={rx.active_tier} is_cuda={rx.is_cuda}")
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        seq = 0
        try:
            for f in range(5):
                seq = send_hml_udp_frame(s, ("127.0.0.1", port), tx_payload, stream_id=1, seq_start=seq)
                if has_torch:
                    t = rx.poll_torch(timeout_ms=1000, copy=True)
                    assert t is not None, f"timeout on frame {f}"
                    got = _torch_tensor_to_bytes(t)
                else:
                    try:
                        import numpy as np  # type: ignore  # noqa: F401

                        arr = rx.poll_numpy(timeout_ms=1000, copy=True)
                        assert arr is not None, f"timeout on frame {f}"
                        got = arr.tobytes()
                    except ImportError:
                        ptr = rx._lib.hml_py_poll_dlpack(rx._handle, 1000)
                        assert ptr, f"timeout on frame {f}"
                        data_ptr = ctypes.c_void_p.from_address(ptr).value
                        got = ctypes.string_at(data_ptr, frame_bytes)
                        rx._lib.hml_py_release_dlpack(ptr)
                assert got == tx_payload, f"payload mismatch on frame {f}"

            # Verify zero aliasing & post-close lifetime safety:
            # hold 3 live zero-copy tensors simultaneously across rx.close().
            p_a = bytes([0x11] * frame_bytes)
            p_b = bytes([0x22] * frame_bytes)
            p_c = bytes([0x33] * frame_bytes)
            held = []
            for p_item in (p_a, p_b, p_c):
                seq = send_hml_udp_frame(s, ("127.0.0.1", port), p_item, stream_id=1, seq_start=seq)
                if has_torch:
                    t = rx.poll_torch(timeout_ms=1000, copy=False)
                    assert t is not None, "timeout on multi-tensor check"
                    held.append(t)
                else:
                    try:
                        import numpy as np  # type: ignore  # noqa: F401

                        arr = rx.poll_numpy(timeout_ms=1000, copy=False)
                        assert arr is not None, "timeout on multi-tensor check"
                        held.append(arr)
                    except ImportError:
                        cap = rx.poll_capsule(timeout_ms=1000)
                        assert cap is not None, "timeout on multi-tensor check"
                        held.append(cap)

            seq = send_hml_udp_frame(s, ("127.0.0.1", port), tx_payload, stream_id=1, seq_start=seq)
            unconsumed = rx.poll_capsule(timeout_ms=1000)
            assert unconsumed is not None, "timeout on unconsumed capsule check"
            del unconsumed

            # Verify _DLPackTensor rejects double consumption and is isolated from
            # global ctypes.pythonapi.PyCapsule_* argtypes mutations (e.g. by PyTorch).
            orig_is_valid_argtypes = ctypes.pythonapi.PyCapsule_IsValid.argtypes
            orig_get_ptr_argtypes = ctypes.pythonapi.PyCapsule_GetPointer.argtypes
            try:
                ctypes.pythonapi.PyCapsule_IsValid.argtypes = [ctypes.py_object, ctypes.c_char_p]
                ctypes.pythonapi.PyCapsule_GetPointer.argtypes = [ctypes.py_object, ctypes.c_char_p]
                seq = send_hml_udp_frame(s, ("127.0.0.1", port), tx_payload, stream_id=1, seq_start=seq)
                dl_once = rx.poll_dlpack(timeout_ms=1000)
                assert dl_once is not None, "timeout on double-consume check"
                cap_first = dl_once.__dlpack__()
                assert cap_first is not None
                assert _PyCapsule_IsValid(id(cap_first), b"dltensor") == 1
                assert ctypes.pythonapi.PyCapsule_IsValid(cap_first, b"dltensor") == 1
                try:
                    dl_once.__dlpack__()
                    raise AssertionError("second __dlpack__() call must raise RuntimeError")
                except RuntimeError:
                    pass
                del cap_first, dl_once
            finally:
                ctypes.pythonapi.PyCapsule_IsValid.argtypes = orig_is_valid_argtypes
                ctypes.pythonapi.PyCapsule_GetPointer.argtypes = orig_get_ptr_argtypes
            gc.collect()
        finally:
            s.close()
        st = rx.stats()

    # After `with` exits (rx.close() called): held tensors MUST still be valid & distinct!
    for idx, (obj, want) in enumerate(zip(held, (p_a, p_b, p_c))):
        if has_torch:
            got = _torch_tensor_to_bytes(obj)
        elif hasattr(obj, "tobytes"):
            got = obj.tobytes()
        else:
            cap_addr = id(obj)
            assert _PyCapsule_IsValid(cap_addr, b"dltensor"), f"invalid capsule {idx}"
            ptr = _PyCapsule_GetPointer(cap_addr, b"dltensor")
            assert ptr, f"null capsule pointer {idx}"
            data_ptr = ctypes.c_void_p.from_address(ptr).value
            got = ctypes.string_at(data_ptr, frame_bytes)
        assert got == want, f"aliasing/UAF detected on held tensor {idx}"
    del held
    gc.collect()
    print(
        f"[host_mcu_lite] PASS: frames={st['frames']} bytes={st['bytes']} "
        f"errors={st['errors']} last_lat={st['last_latency_us']:.1f} us (zero-alias + post-close safe)"
    )
    return 0
