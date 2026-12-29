#!/usr/bin/env python3
"""Host-side authenticated HMLC binary control client & Ed25519-signed HML1 OTA engine.

Reuses host_mcu_lite's wire formats directly:
  - Control plane: HMLC v1 (magic 0x484d4c43, HMAC-SHA256 + monotonic seq, CRC-16/CCITT)
  - Wireless OTA:  HML1 v1 (magic 0x484d4c31, stream_id=0x07A0, dual CRC-16/CCITT)
  - Image signing: RFC 8032 Ed25519 over 512 B hml_ota_hdr_t + SHA-256 payload digest

Private Ed25519 keys and the 32-byte control PSK live ONLY in the gitignored
examples/stm32l475_wifi/.keys/ directory and are never printed or logged.
"""

from __future__ import annotations

import hashlib
import hmac
import os
import pathlib
import secrets
import shutil
import socket
import struct
import subprocess
import time
from dataclasses import dataclass
from typing import Any

from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
KEYS_DIR = SCRIPT_DIR / ".keys"
PRIV_KEY_PATH = KEYS_DIR / "ota_ed25519_priv.pem"
PUB_KEY_PATH = KEYS_DIR / "ota_ed25519_pub.bin"
PSK_PATH = KEYS_DIR / "ctrl_psk.bin"
KEYS_HEADER_PATH = KEYS_DIR / "ota_keys.h"
BUILD_DIR = SCRIPT_DIR / "build"

# Wire constants matching include/hml/hml_ctrl.h, include/hml/hml_protocol.h, ota_format.h
HML_MAGIC_FRAME = 0x484D4C31
HML_MAGIC_CTRL = 0x484D4C43
HML_PROTO_VERSION = 1
HML_CTRL_VERSION = 1
HML_FLAG_START = 0x01
HML_FLAG_END = 0x02

HML_OP_NOP = 0x00
HML_OP_PING = 0x01
HML_OP_GET_CAPS = 0x07
HML_OP_STATUS = 0x08
HML_OP_POKE = 0x09
HML_OP_READBACK = 0x0A
HML_OP_ERROR = 0xFF

HML_CTRL_FLAG_REQ = 0x0001
HML_CTRL_FLAG_RESP = 0x0002
HML_CTRL_FLAG_ACK = 0x0004
HML_CTRL_FLAG_ERR = 0x0008
HML_CTRL_FLAG_AUTH = 0x0100

HML_CTRL_ERR_NOAUTH = 0xA1
HML_CTRL_ERR_BADMAC = 0xA2
HML_CTRL_ERR_REPLAY = 0xA3
HML_CTRL_ERR_BADSIG = 0xA4
HML_CTRL_ERR_FLASH = 0xA5
HML_CTRL_ERR_STATE = 0xA6

HML_OTA_HDR_MAGIC = 0x484D4C4F
HML_OTA_HDR_VER = 1
HML_OTA_HDR_SIZE = 512
HML_OTA_FLAG_HANG = 0x00000001
HML_OTA_STREAM_ID = 0x07A0
HML_SLOT_A = 1
HML_SLOT_B = 2
HML_BOOT_SIZE = 32 * 1024

HML_REG_LD1 = 0x0001
HML_REG_LD2_MODE = 0x0002
HML_REG_LD2_BLINK_MS = 0x0003
HML_REG_IMU_CFG = 0x0010
HML_REG_IMU_CTRL1_XL = 0x0011
HML_REG_GUARD_CFG = 0x0012
HML_REG_LIVE_TILT_X100 = 0x0020
HML_REG_LIVE_AMAG_X1000 = 0x0021
HML_REG_TEMP_RH = 0x0022
HML_REG_AUTH_STATS = 0x0030
HML_REG_OTA_INFO = 0x0040
HML_REG_OTA_SIG_FAILS = 0x0041
HML_REG_OTA_BEGIN = 0x0050
HML_REG_OTA_COMMIT = 0x0051
HML_REG_OTA_REBOOT = 0x0052
HML_REG_OTA_STAGED = 0x0053
HML_OTA_REBOOT_MAGIC = 0xB00710AD

DATA_PORT = 55101
TRIGGER_PORT = 55102


def crc16_ccitt(data: bytes) -> int:
    crc = 0xFFFF
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            if crc & 0x8000:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF
    return crc


def _c_byte_array(data: bytes) -> str:
    rows = []
    for i in range(0, len(data), 8):
        rows.append("    " + ", ".join(f"0x{b:02x}" for b in data[i : i + 8]))
    return ",\n".join(rows)


def generate_keys(force: bool = False) -> dict[str, Any]:
    """Generate fresh Ed25519 keypair + random 32-byte HMAC-SHA256 PSK into .keys/."""
    KEYS_DIR.mkdir(parents=True, exist_ok=True)
    if not force and PRIV_KEY_PATH.exists() and PSK_PATH.exists() and KEYS_HEADER_PATH.exists():
        pub = PUB_KEY_PATH.read_bytes()
        return {"created": False, "pubkey_prefix": pub[:8].hex(), "keys_dir": str(KEYS_DIR)}

    priv = Ed25519PrivateKey.generate()
    pub = priv.public_key().public_bytes(
        encoding=serialization.Encoding.Raw,
        format=serialization.PublicFormat.Raw,
    )
    pem = priv.private_bytes(
        encoding=serialization.Encoding.PEM,
        format=serialization.PrivateFormat.PKCS8,
        encryption_algorithm=serialization.NoEncryption(),
    )
    psk = secrets.token_bytes(32)

    PRIV_KEY_PATH.write_bytes(pem)
    os.chmod(PRIV_KEY_PATH, 0o600)
    PUB_KEY_PATH.write_bytes(pub)
    PSK_PATH.write_bytes(psk)
    os.chmod(PSK_PATH, 0o600)

    hdr = (
        "#ifndef HML_OTA_KEYS_H\n"
        "#define HML_OTA_KEYS_H\n\n"
        "#include <stdint.h>\n\n"
        "/* AUTO-GENERATED LOCAL KEY MATERIAL (GITIGNORED — DO NOT COMMIT). */\n"
        "#define HML_OTA_KEYS_ARE_PLACEHOLDER 0\n\n"
        "static const uint8_t HML_OTA_ED25519_PUBKEY[32] = {\n"
        f"{_c_byte_array(pub)}\n"
        "};\n\n"
        "static const uint8_t HML_CTRL_PSK[32] = {\n"
        f"{_c_byte_array(psk)}\n"
        "};\n\n"
        "#endif /* HML_OTA_KEYS_H */\n"
    )
    KEYS_HEADER_PATH.write_text(hdr)
    os.chmod(KEYS_HEADER_PATH, 0o600)
    return {"created": True, "pubkey_prefix": pub[:8].hex(), "keys_dir": str(KEYS_DIR)}


def load_keys() -> tuple[Ed25519PrivateKey, bytes, bytes]:
    if not PRIV_KEY_PATH.exists() or not PSK_PATH.exists():
        generate_keys(force=False)
    priv = serialization.load_pem_private_key(PRIV_KEY_PATH.read_bytes(), password=None)
    pub = PUB_KEY_PATH.read_bytes()
    psk = PSK_PATH.read_bytes()
    return priv, pub, psk


def sign_ota_image(
    raw_bin: bytes,
    target_slot: int,
    fw_version: int,
    policy_name: str,
    priv_key: Ed25519PrivateKey | None = None,
    flags: int = 0,
    tamper_bit: bool = False,
) -> bytes:
    """Wrap raw slot binary in a 512 B Ed25519-signed hml_ota_hdr_t."""
    if priv_key is None:
        priv_key, _, _ = load_keys()
    # Pad image payload to 8-byte boundary for STM32L4 64-bit Flash writes.
    pad_n = (-len(raw_bin)) % 8
    payload = raw_bin + (b"\xFF" * pad_n)
    digest = hashlib.sha256(payload).digest()
    pname = policy_name.encode("ascii", errors="replace")[:31].ljust(32, b"\x00")
    covered = struct.pack(
        "<IHHIII32s32s",
        HML_OTA_HDR_MAGIC,
        HML_OTA_HDR_VER,
        target_slot,
        len(payload),
        fw_version,
        flags,
        pname,
        digest,
    )
    assert len(covered) == 84
    sig = priv_key.sign(covered)
    assert len(sig) == 64
    hdr = covered + sig + (b"\x00" * (HML_OTA_HDR_SIZE - 84 - 64))
    assert len(hdr) == HML_OTA_HDR_SIZE
    full = bytearray(hdr + payload)
    if tamper_bit:
        # Flip 1 bit inside the firmware payload to prove SHA-256 + Ed25519 rejection.
        full[HML_OTA_HDR_SIZE + min(128, len(payload) - 1)] ^= 0x01
    return bytes(full)


def build_hml_ctrl_packet(
    op: int,
    inner: bytes,
    psk: bytes,
    seq: int,
    authenticated: bool = True,
    corrupt_mac: bool = False,
) -> bytes:
    if authenticated:
        payload_len = 4 + len(inner) + 16
        flags = HML_CTRL_FLAG_REQ | HML_CTRL_FLAG_AUTH
        hdr = struct.pack("!IBBHHH", HML_MAGIC_CTRL, HML_CTRL_VERSION, op, flags, payload_len, 0)
        seq_bytes = struct.pack("!I", seq)
        mac = hmac.new(psk, hdr + seq_bytes + inner, hashlib.sha256).digest()[:16]
        if corrupt_mac:
            mac = bytes([mac[0] ^ 0xFF]) + mac[1:]
        body = hdr + seq_bytes + inner + mac
    else:
        flags = HML_CTRL_FLAG_REQ
        hdr = struct.pack("!IBBHHH", HML_MAGIC_CTRL, HML_CTRL_VERSION, op, flags, len(inner), 0)
        body = hdr + inner
    return body + struct.pack("!H", crc16_ccitt(body))


def parse_hml_ctrl_response(raw: bytes) -> dict[str, Any]:
    if len(raw) < 14:
        return {"ok": False, "err": "short", "len": len(raw)}
    magic, ver, op, flags, plen, _rsvd = struct.unpack("!IBBHHH", raw[:12])
    if magic != HML_MAGIC_CTRL or ver != HML_CTRL_VERSION or len(raw) != 12 + plen + 2:
        return {"ok": False, "err": "bad_hdr", "magic": hex(magic)}
    crc_rx = struct.unpack("!H", raw[12 + plen :])[0]
    if crc16_ccitt(raw[: 12 + plen]) != crc_rx:
        return {"ok": False, "err": "bad_crc"}
    payload = raw[12 : 12 + plen]
    ack = bool(flags & HML_CTRL_FLAG_ACK)
    err_code = payload[0] if (not ack and len(payload) >= 1) else 0
    return {"ok": ack, "op": op, "flags": flags, "payload": payload, "err_code": err_code}


def build_hml1_ota_frame(session_id: int, offset: int, chunk: bytes, seq: int) -> bytes:
    """Wrap an OTA chunk inside a real HML1 v1 framed UDP datagram (dual CRC-16)."""
    pl = struct.pack("!II", session_id, offset) + chunk
    ts_us = time.monotonic_ns() // 1000
    # Exact HML v1 28-byte header (bytes 0..25 covered by hdr_crc16):
    # 0 u32 magic, 4 u8 ver, 5 u8 flags, 6 u16 stream, 8 u32 seq, 12 u16 frag_idx,
    # 14 u16 frag_cnt, 16 u64 ts_us, 24 u16 payload_len, 26 u16 hdr_crc
    hdr26 = struct.pack(
        "!IBBHIHHQH",
        HML_MAGIC_FRAME,
        HML_PROTO_VERSION,
        HML_FLAG_START | HML_FLAG_END,
        HML_OTA_STREAM_ID,
        seq,
        0,
        1,
        ts_us,
        len(pl),
    )
    assert len(hdr26) == 26
    hdr_crc = crc16_ccitt(hdr26)
    pl_crc = crc16_ccitt(pl)
    return hdr26 + struct.pack("!H", hdr_crc) + pl + struct.pack("!H", pl_crc)


@dataclass
class HmlCtrlClient:
    ip: str
    psk: bytes
    local_port: int = DATA_PORT
    seq: int = 1
    timeout_s: float = 2.5

    def _exchange(self, pkt: bytes, timeout_s: float | None = None, retries: int = 2) -> dict[str, Any]:
        last_err: Exception | None = None
        for _ in range(retries):
            sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            sock.bind(("0.0.0.0", self.local_port))
            sock.settimeout(timeout_s or self.timeout_s)
            try:
                sock.sendto(pkt, (self.ip, TRIGGER_PORT))
                data, _ = sock.recvfrom(1500)
                return parse_hml_ctrl_response(data)
            except Exception as exc:
                last_err = exc
            finally:
                sock.close()
        return {"ok": False, "err": f"timeout_or_io:{last_err}", "err_code": 0}

    def send_op(
        self,
        op: int,
        inner: bytes = b"",
        authenticated: bool = True,
        corrupt_mac: bool = False,
        seq_override: int | None = None,
        timeout_s: float | None = None,
        retries: int = 2,
    ) -> dict[str, Any]:
        use_seq = self.seq if seq_override is None else seq_override
        if seq_override is None and authenticated and not corrupt_mac:
            self.seq += 1
        pkt = build_hml_ctrl_packet(op, inner, self.psk, use_seq, authenticated, corrupt_mac)
        res = self._exchange(pkt, timeout_s=timeout_s, retries=retries)
        res["seq"] = use_seq
        return res

    def read_reg(self, addr: int) -> tuple[bool, int, dict[str, Any]]:
        res = self.send_op(HML_OP_READBACK, struct.pack("!I", addr))
        if res["ok"] and len(res["payload"]) == 8:
            _a, val = struct.unpack("!II", res["payload"])
            return True, val, res
        return False, 0, res

    def poke_reg(
        self,
        addr: int,
        val: int,
        authenticated: bool = True,
        corrupt_mac: bool = False,
        seq_override: int | None = None,
        timeout_s: float | None = None,
    ) -> tuple[bool, int, dict[str, Any]]:
        res = self.send_op(
            HML_OP_POKE,
            struct.pack("!II", addr, val),
            authenticated=authenticated,
            corrupt_mac=corrupt_mac,
            seq_override=seq_override,
            timeout_s=timeout_s,
        )
        if res["ok"] and len(res["payload"]) == 8:
            _a, rval = struct.unpack("!II", res["payload"])
            return True, rval, res
        return False, 0, res


def build_factory_image(fw_version: int = 1, policy_name: str = "policy_a_416hz") -> pathlib.Path:
    """Build hml_boot.bin + signed Slot A and stitch into build/stm32l475_ota_factory.bin."""
    generate_keys(force=False)
    priv, _, _ = load_keys()
    env = os.environ.copy()
    subprocess.run(
        ["make", "-C", str(SCRIPT_DIR), "ota-boot", "slot-a", f"FW_VERSION={fw_version}"],
        env=env,
        check=True,
    )
    boot = (BUILD_DIR / "hml_boot.bin").read_bytes()
    assert len(boot) <= HML_BOOT_SIZE, f"Bootloader too large: {len(boot)} > {HML_BOOT_SIZE}"
    slot_a_raw = (BUILD_DIR / "stm32l475_slot_a.bin").read_bytes()
    slot_a_signed = sign_ota_image(slot_a_raw, HML_SLOT_A, fw_version, policy_name, priv_key=priv)
    factory = boot.ljust(HML_BOOT_SIZE, b"\xFF") + slot_a_signed
    out = BUILD_DIR / "stm32l475_ota_factory.bin"
    out.write_bytes(factory)
    print(f"[OTA] Factory image ready: {out} ({len(factory):,} B: boot={len(boot):,} B + signed Slot A={len(slot_a_signed):,} B)")
    return out


def ota_push_wireless(
    client: HmlCtrlClient,
    target_slot: int,
    raw_bin: bytes,
    fw_version: int,
    policy_name: str,
    priv_key: Ed25519PrivateKey | None = None,
    flags: int = 0,
    tamper_bit: bool = False,
    chunk_size: int = 1024,
) -> dict[str, Any]:
    """Stream an Ed25519-signed image wirelessly over HML1 framed UDP + HMLC ACKs."""
    signed = sign_ota_image(
        raw_bin,
        target_slot=target_slot,
        fw_version=fw_version,
        policy_name=policy_name,
        priv_key=priv_key,
        flags=flags,
        tamper_bit=tamper_bit,
    )
    total = len(signed)
    t0 = time.monotonic()

    ok, begin_val, begin_res = client.poke_reg(HML_REG_OTA_BEGIN, total, timeout_s=10.0)
    if not ok:
        return {"ok": False, "stage": "begin", "res": begin_res}
    session_id = (begin_val >> 16) & 0xFFFF
    actual_slot = begin_val & 0xFFFF
    if actual_slot != target_slot:
        return {"ok": False, "stage": "slot_mismatch", "expected": target_slot, "got": actual_slot}

    chunks_sent = 0
    seq = 1
    off = 0
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind(("0.0.0.0", client.local_port))
    sock.settimeout(2.5)
    try:
        while off < total:
            chunk = signed[off : off + chunk_size]
            pkt = build_hml1_ota_frame(session_id, off, chunk, seq)
            acked = False
            for _attempt in range(5):
                sock.sendto(pkt, (client.ip, TRIGGER_PORT))
                try:
                    data, _ = sock.recvfrom(512)
                    rsp = parse_hml_ctrl_response(data)
                    if rsp["ok"] and len(rsp["payload"]) == 8:
                        rx_off, _staged = struct.unpack("!II", rsp["payload"])
                        if rx_off == off:
                            acked = True
                            break
                except socket.timeout:
                    continue
            if not acked:
                return {"ok": False, "stage": "chunk_timeout", "offset": off, "total": total}
            off += len(chunk)
            seq += 1
            chunks_sent += 1
            if chunks_sent % 16 == 0 or off == total:
                pct = int(100 * off / total)
                bar = "#" * (pct // 5) + "." * (20 - pct // 5)
                print(f"  [OTA] [{bar}] {pct:3d}% ({off:,}/{total:,} B, {chunks_sent} HML1 chunks)")
    finally:
        sock.close()

    transfer_s = round(time.monotonic() - t0, 2)
    t_v = time.monotonic()
    ok_c, commit_val, commit_res = client.poke_reg(HML_REG_OTA_COMMIT, target_slot, timeout_s=8.0)
    verify_s = round(time.monotonic() - t_v, 2)
    return {
        "ok": ok_c,
        "stage": "commit",
        "target_slot": "A" if target_slot == HML_SLOT_A else "B",
        "total_bytes": total,
        "chunks": chunks_sent,
        "transfer_s": transfer_s,
        "verify_s": verify_s,
        "kbps": round((total / 1024.0) / max(0.01, transfer_s), 2),
        "commit_val": hex(commit_val),
        "err_code": hex(commit_res.get("err_code", 0)),
    }


def flash_factory_stlink(factory_bin: pathlib.Path, mount_dir: pathlib.Path) -> float:
    if not mount_dir.is_dir():
        raise RuntimeError(f"ST-LINK mass-storage not mounted at {mount_dir}")
    t0 = time.monotonic()
    shutil.copyfile(factory_bin, mount_dir / factory_bin.name)
    subprocess.run(["sync"], check=False)
    time.sleep(2.5)
    fail_txt = mount_dir / "FAIL.TXT"
    if fail_txt.exists():
        raise RuntimeError(f"ST-LINK FAIL.TXT: {fail_txt.read_text(errors='replace').strip()}")
    return round(time.monotonic() - t0, 2)
