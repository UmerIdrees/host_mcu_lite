#!/usr/bin/env python3
"""Host-side Wi-Fi benchmark harness for STM32L475VGT6 (B-L475E-IOT01A + ISM43362).

Drives the unmodified C11 host_mcu_lite firmware running on physical ARM Cortex-M4F
silicon over real 2.4 GHz Wi-Fi (VirtualBox NAT UDP hole-punching: 55101/14791 <-> 55102).

Wi-Fi credentials are read ONLY from environment variables STM32_WIFI_SSID and
STM32_WIFI_PASS when --connect-wifi is passed; nothing is hardcoded or logged.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import pathlib
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib

import serial

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parents[1]
BIN_PATH = SCRIPT_DIR / "build" / "stm32l475_hml_wifi.bin"
HML_HOST = REPO_ROOT / "build" / "host" / "hml_host" / "hml_host"
HML_HOST_ROCE = REPO_ROOT / "build" / "host" / "roce_demux" / "hml_host_roce"
PY_BRIDGE = REPO_ROOT / "build" / "examples" / "holoscan_operator" / "libhml_py_bridge.so"

DATA_PORT = 55101
ROCE_PORT = 14791
TRIGGER_PORT = 55102
MAX_FRAG = 1428


def _bar(pct: int, width: int = 20) -> str:
    pct = max(0, min(100, pct))
    filled = int(width * pct / 100)
    return "[" + ("#" * filled) + ("." * (width - filled)) + f"] {pct:3d}%"


def _drain(s: serial.Serial) -> None:
    while s.read(4096):
        pass


def _cmd(s: serial.Serial, line: str, expect: str, timeout: float = 10.0) -> str:
    _drain(s)
    s.write((line + "\r\n").encode())
    deadline = time.time() + timeout
    buf = ""
    while time.time() < deadline:
        chunk = s.read(4096)
        if chunk:
            buf += chunk.decode(errors="replace")
            if expect in buf:
                break
        else:
            time.sleep(0.03)
    return buf


def _read_line(s: serial.Serial, prefix: str, timeout: float = 20.0) -> str:
    deadline = time.time() + timeout
    buf = ""
    while time.time() < deadline:
        chunk = s.read(4096)
        if chunk:
            buf += chunk.decode(errors="replace")
            for ln in buf.splitlines():
                if ln.strip().startswith(prefix):
                    return ln.strip()
        else:
            time.sleep(0.03)
    return f"{prefix}_TIMEOUT (tail={buf[-160:]!r})"


def _send_trigger(ip: str, cmd: str, local_port: int = DATA_PORT, expect_pong: bool = False) -> str:
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    u.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    u.bind(("0.0.0.0", local_port))
    u.settimeout(3.0)
    u.sendto(cmd.encode(), (ip, TRIGGER_PORT))
    reply = ""
    if expect_pong:
        data, _ = u.recvfrom(128)
        reply = data.decode(errors="replace")
    u.close()
    return reply


def _run_with_rusage(cmd: list[str], timeout_s: float) -> tuple[int, str, str, bool, float, int]:
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    out_buf: list[str] = []
    err_buf: list[str] = []

    def _pipe(p, d):
        try:
            d.append(p.read())
        finally:
            p.close()

    to = threading.Thread(target=_pipe, args=(proc.stdout, out_buf), daemon=True)
    te = threading.Thread(target=_pipe, args=(proc.stderr, err_buf), daemon=True)
    to.start()
    te.start()

    timed_out = False
    deadline = time.monotonic() + timeout_s
    sig_sent = False
    kill_at = 0.0
    status = 0
    ru = None
    while True:
        pid, st, r = os.wait4(proc.pid, os.WNOHANG)
        if pid != 0:
            status, ru = st, r
            break
        now = time.monotonic()
        if not sig_sent and now >= deadline:
            timed_out = True
            sig_sent = True
            kill_at = now + 3.0
            try:
                proc.send_signal(2)
            except ProcessLookupError:
                pass
        elif sig_sent and now >= kill_at:
            try:
                proc.kill()
            except ProcessLookupError:
                pass
            _, status, ru = os.wait4(proc.pid, 0)
            break
        time.sleep(0.05)

    to.join(timeout=3.0)
    te.join(timeout=3.0)
    cpu_s = (ru.ru_utime + ru.ru_stime) if ru else 0.0
    rss_kb = int(ru.ru_maxrss) if ru else 0
    return os.waitstatus_to_exitcode(status), "".join(out_buf), "".join(err_buf), timed_out, cpu_s, rss_kb


def _run_receiver_live(
    cmd: list[str], idle_s: float = 3.0, max_s: float = 180.0, start_grace_s: float = 8.0
) -> tuple[int, str, str, float, float, int]:
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, bufsize=1)
    out_lines: list[str] = []
    err_buf: list[str] = []
    state = {"t_first": None, "t_last": None}
    lock = threading.Lock()

    def _dout():
        try:
            for ln in proc.stdout:
                if ln.strip():
                    now = time.monotonic()
                    with lock:
                        if ln.startswith("frame ") or ln.startswith("host "):
                            if state["t_first"] is None:
                                state["t_first"] = now
                        state["t_last"] = now
                out_lines.append(ln)
        finally:
            proc.stdout.close()

    def _derr():
        try:
            err_buf.append(proc.stderr.read())
        finally:
            proc.stderr.close()

    to = threading.Thread(target=_dout, daemon=True)
    te = threading.Thread(target=_derr, daemon=True)
    to.start()
    te.start()

    t0 = time.monotonic()
    sig_sent = False
    kill_at = 0.0
    status = 0
    ru = None
    while True:
        pid, st, r = os.wait4(proc.pid, os.WNOHANG)
        if pid != 0:
            status, ru = st, r
            break
        now = time.monotonic()
        with lock:
            tl = state["t_last"]
        if not sig_sent:
            stop = (
                (now - t0 >= max_s)
                or (tl is not None and (now - tl >= idle_s))
                or (tl is None and (now - t0 >= start_grace_s))
            )
            if stop:
                sig_sent = True
                kill_at = now + 3.0
                try:
                    proc.send_signal(2)
                except ProcessLookupError:
                    pass
        elif now >= kill_at:
            try:
                proc.kill()
            except ProcessLookupError:
                pass
            _, status, ru = os.wait4(proc.pid, 0)
            break
        time.sleep(0.05)

    to.join(timeout=3.0)
    te.join(timeout=3.0)
    cpu_s = (ru.ru_utime + ru.ru_stime) if ru else 0.0
    rss_kb = int(ru.ru_maxrss) if ru else 0
    with lock:
        tf, tl = state["t_first"], state["t_last"]
    span = max(0.001, (tl - tf)) if (tf is not None and tl is not None and tl > tf) else 0.001
    return os.waitstatus_to_exitcode(status), "".join(out_lines), "".join(err_buf), span, cpu_s, rss_kb


def _parse_mcu_line(line: str) -> dict:
    d: dict = {"raw": line}
    for key in ("frames", "bytes", "dgrams", "pkts", "ms", "retries", "err", "heap_used", "heap_free", "spi_hz"):
        m = re.search(rf"\b{key}=(\d+)", line)
        if m:
            d[key] = int(m.group(1))
    m_k = re.search(r"\bgoodput_kbs=([0-9.]+)", line)
    if m_k:
        d["tx_kbs"] = float(m_k.group(1))
    return d


def _verify_sensor_dump(dump_path: pathlib.Path, frames: int) -> tuple[bool, float, float]:
    raw = dump_path.read_bytes()
    if len(raw) != frames * 1024:
        return False, 999.0, 0.0
    max_err = 0.0
    anom_peak = 0.0
    for f in range(frames):
        vals = struct.unpack_from("<256f", raw, f * 1024)
        is_anom = (f % 10) == 9
        for i, v in enumerate(vals):
            exp = math.sin(2.0 * math.pi * 3.0 * i / 256.0)
            if is_anom and 85 <= i < 128:
                exp += 2.5 * math.sin(2.0 * math.pi * 25.0 * i / 256.0)
            err = abs(v - exp)
            if err > max_err:
                max_err = err
            if is_anom and abs(v) > anom_peak:
                anom_peak = abs(v)
    return (max_err < 1e-4), max_err, anom_peak


def _run_hml(
    s: serial.Serial, ip: str, frames: int, frame_size: int, sleep_ms: int,
    delay_ms: int = 1200, frag_sleep_ms: int = 0, sensor: bool = False,
    dump_path: pathlib.Path | None = None, max_s: float = 180.0,
) -> dict:
    trigger = f"SENSOR:{frames}:{sleep_ms}:{delay_ms}" if sensor else f"HML:{frames}:{frame_size}:{sleep_ms}:{delay_ms}:{frag_sleep_ms}"
    prefix = "SENSOR_DONE" if sensor else "HML_DONE"
    _drain(s)
    _send_trigger(ip, trigger, local_port=DATA_PORT)
    cmd = [
        str(HML_HOST), "--port", str(DATA_PORT),
        "--frames", str(frames), "--max-frame", str(max(65536, frame_size * 2)),
    ]
    if dump_path is not None:
        cmd.extend(["--dump", str(dump_path)])
    else:
        cmd.append("--verbose")

    if dump_path is not None:
        rc, out, err, to, cpu_s, rss_kb = _run_with_rusage(cmd, max_s)
        span = 0.0
    else:
        rc, out, err, span, cpu_s, rss_kb = _run_receiver_live(cmd, idle_s=3.5, max_s=max_s, start_grace_s=10.0)
        to = False

    mcu = _parse_mcu_line(_read_line(s, prefix, timeout=20.0))
    combined = out + "\n" + err
    m_sum = re.search(r"summary frames=(\d+) bytes=(\d+) eof=(\d+) last_hash=(0x[0-9a-fA-F]+)", combined)
    m_re = re.search(
        r"reasm frames_ok=(\d+) frames_dropped=(\d+) frags_recv=(\d+) gaps=(\d+) crc_fail=(\d+) proto_fail=(\d+)",
        combined,
    )
    ok = int(m_re.group(1)) if m_re else 0
    nbytes = int(m_sum.group(2)) if m_sum else 0
    frags = int(m_re.group(3)) if m_re else 0
    mcu_s = max(0.001, mcu.get("ms", 0) / 1000.0) if mcu.get("ms") else max(0.001, span)
    exp_frags = frames * ((frame_size + MAX_FRAG - 1) // MAX_FRAG)
    wire_bytes = nbytes + frags * (28 + 2 + 20 + 8)
    return {
        "mode": "SENSOR" if sensor else "HML",
        "frame_size": frame_size, "sleep_ms": sleep_ms, "frag_sleep_ms": frag_sleep_ms,
        "frames_ok": ok, "expected_frames": frames,
        "loss_pct": round(100.0 * (frames - ok) / frames, 2),
        "frags": frags, "expected_frags": exp_frags,
        "drops": int(m_re.group(2)) if m_re else 0,
        "gaps": int(m_re.group(4)) if m_re else 0,
        "crc_fail": int(m_re.group(5)) if m_re else 0,
        "proto_fail": int(m_re.group(6)) if m_re else 0,
        "bytes": nbytes,
        "mcu_ms": mcu.get("ms", 0),
        "tx_kbs": mcu.get("tx_kbs", 0.0),
        "rx_kbs": round((nbytes / 1024.0) / mcu_s, 2),
        "pps": round(frags / mcu_s, 1),
        "payload_mbps": round((nbytes * 8.0) / mcu_s / 1e6, 3),
        "wire_mbps": round((wire_bytes * 8.0) / mcu_s / 1e6, 3),
        "cpu_pct": round(100.0 * cpu_s / mcu_s, 2),
        "rss_kb": rss_kb,
        "retries": mcu.get("retries", 0),
        "errs": mcu.get("err", 0),
        "heap_used": mcu.get("heap_used", 0),
        "heap_free": mcu.get("heap_free", 0),
        "timed_out": to,
        "mcu_raw": mcu["raw"],
    }


def _run_raw(
    s: serial.Serial, ip: str, frames: int, frame_size: int, sleep_ms: int,
    delay_ms: int = 1200, frag_sleep_ms: int = 0, idle_s: float = 3.0,
) -> dict:
    frag_cnt = (frame_size + MAX_FRAG - 1) // MAX_FRAG
    exp_dg = frames * frag_cnt
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    u.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    u.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024 * 1024)
    u.bind(("0.0.0.0", DATA_PORT))
    _drain(s)
    u.sendto(f"RAW:{frames}:{frame_size}:{sleep_ms}:{delay_ms}:{frag_sleep_ms}".encode(), (ip, TRIGGER_PORT))
    u.settimeout(delay_ms / 1000.0 + 6.0)
    seen: dict[int, set[int]] = {}
    dgrams = 0
    total_bytes = 0
    t_first = None
    t_last = None
    while dgrams < exp_dg:
        try:
            data, _ = u.recvfrom(2048)
        except socket.timeout:
            break
        now = time.monotonic()
        if t_first is None:
            t_first = now
            u.settimeout(idle_s)
        t_last = now
        dgrams += 1
        total_bytes += len(data)
        if len(data) >= 8:
            fno, fidx = struct.unpack_from(">II", data, 0)
            seen.setdefault(fno, set()).add(fidx)
    u.close()
    mcu = _parse_mcu_line(_read_line(s, "RAW_DONE", timeout=20.0))
    ok = sum(1 for v in seen.values() if len(v) == frag_cnt)
    span = max(0.001, (t_last - t_first)) if (t_first is not None and t_last is not None and t_last > t_first) else 0.001
    mcu_s = max(0.001, mcu.get("ms", 0) / 1000.0) if mcu.get("ms") else span
    return {
        "mode": "RAW",
        "frame_size": frame_size, "sleep_ms": sleep_ms, "frag_sleep_ms": frag_sleep_ms,
        "frames_ok": ok, "expected_frames": frames,
        "loss_pct": round(100.0 * (frames - ok) / frames, 2),
        "frags": dgrams, "expected_frags": exp_dg,
        "bytes": total_bytes, "mcu_ms": mcu.get("ms", 0),
        "tx_kbs": mcu.get("tx_kbs", 0.0),
        "rx_kbs": round((total_bytes / 1024.0) / mcu_s, 2),
        "pps": round(dgrams / mcu_s, 1),
        "payload_mbps": round((total_bytes * 8.0) / mcu_s / 1e6, 3),
        "wire_mbps": round(((total_bytes + dgrams * 28) * 8.0) / mcu_s / 1e6, 3),
        "retries": mcu.get("retries", 0),
        "errs": mcu.get("err", 0),
        "mcu_raw": mcu["raw"],
    }


def _run_roce(
    s: serial.Serial, ip: str, frames: int, frame_size: int, pmtu: int,
    sleep_ms: int, delay_ms: int = 1200, frag_sleep_ms: int = 0, max_s: float = 240.0,
) -> dict:
    trigger = f"ROCE:{frames}:{frame_size}:{pmtu}:{sleep_ms}:{delay_ms}:{frag_sleep_ms}"
    _drain(s)
    _send_trigger(ip, trigger, local_port=ROCE_PORT)
    cmd = [
        str(HML_HOST_ROCE), "--port", str(ROCE_PORT),
        "--window-base", "0x100000", "--window-len", "65536",
        "--frame-size", str(frame_size), "--rkey", "0xdeadbeef",
        "--qp", "0x1234", "--frames", str(frames), "--verbose",
    ]
    rc, out, err, span, cpu_s, rss_kb = _run_receiver_live(cmd, idle_s=3.5, max_s=max_s, start_grace_s=10.0)
    to = False
    mcu = _parse_mcu_line(_read_line(s, "ROCE_DONE", timeout=20.0))
    combined = out + "\n" + err
    m_st = re.search(
        r"stats pkts=(\d+) icrc_err=(\d+) writes=(\d+) bytes=(\d+) eof_frames=(\d+) "
        r"psn_gaps=(\d+) proto_err=(\d+) meta_drops=(\d+)",
        combined,
    )
    m_ho = re.search(r"host frames=(\d+) bytes=(\d+) bad_len=(\d+) bad_crc=(\d+)", combined)
    pkts = int(m_st.group(1)) if m_st else 0
    ok = int(m_ho.group(1)) if m_ho else 0
    hbytes = int(m_ho.group(2)) if m_ho else 0
    mcu_s = max(0.001, mcu.get("ms", 0) / 1000.0) if mcu.get("ms") else 0.001
    exp_pkts = frames * ((frame_size + pmtu - 1) // pmtu + 1)
    wire_bytes = hbytes + pkts * (60 + 28)
    return {
        "mode": "ROCE",
        "frame_size": frame_size, "pmtu": pmtu, "sleep_ms": sleep_ms,
        "frames_ok": ok, "expected_frames": frames,
        "loss_pct": round(100.0 * (frames - ok) / frames, 2),
        "pkts": pkts, "expected_pkts": exp_pkts,
        "icrc_err": int(m_st.group(2)) if m_st else -1,
        "eof_frames": int(m_st.group(5)) if m_st else 0,
        "psn_gaps": int(m_st.group(6)) if m_st else -1,
        "proto_err": int(m_st.group(7)) if m_st else -1,
        "meta_drops": int(m_st.group(8)) if m_st else -1,
        "bad_len": int(m_ho.group(3)) if m_ho else -1,
        "bad_crc": int(m_ho.group(4)) if m_ho else -1,
        "bytes": hbytes, "mcu_ms": mcu.get("ms", 0),
        "tx_kbs": mcu.get("tx_kbs", 0.0),
        "rx_kbs": round((hbytes / 1024.0) / mcu_s, 2),
        "pps": round(pkts / mcu_s, 1),
        "payload_mbps": round((hbytes * 8.0) / mcu_s / 1e6, 3),
        "wire_mbps": round((wire_bytes * 8.0) / mcu_s / 1e6, 3),
        "cpu_pct": round(100.0 * cpu_s / mcu_s, 2),
        "rss_kb": rss_kb,
        "retries": mcu.get("retries", 0),
        "errs": mcu.get("err", 0),
        "heap_used": mcu.get("heap_used", 0),
        "heap_free": mcu.get("heap_free", 0),
        "timed_out": to,
        "mcu_raw": mcu["raw"],
    }


def _run_roce_pcap(s: serial.Serial, ip: str, pcap_path: pathlib.Path) -> dict:
    frames, fsz, pmtu = 2, 2501, 1024
    exp_pkts = frames * ((fsz + pmtu - 1) // pmtu + 1)
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    u.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    u.bind(("0.0.0.0", ROCE_PORT))
    _drain(s)
    u.sendto(f"ROCE:{frames}:{fsz}:{pmtu}:20:1200:0".encode(), (ip, TRIGGER_PORT))
    u.settimeout(6.0)
    raw_pkts: list[bytes] = []
    while len(raw_pkts) < exp_pkts:
        try:
            d, _ = u.recvfrom(2048)
        except socket.timeout:
            break
        raw_pkts.append(d)
        u.settimeout(2.0)
    u.close()
    mcu = _read_line(s, "ROCE_DONE", timeout=15.0)
    eth_hdr = b"\x00\x11\x22\x33\x44\x55\x00\x80\xe1\x00\x00\x01\x08\x00"
    now = time.time()
    verified = 0
    lines = []
    with pcap_path.open("wb") as f:
        f.write(struct.pack("<IHHiIII", 0xA1B2C3D4, 2, 4, 0, 0, 65535, 1))
        for idx, pkt in enumerate(raw_pkts):
            fr = eth_hdr + pkt
            sec = int(now)
            usec = int((now - sec) * 1e6) + idx
            f.write(struct.pack("<IIII", sec, usec, len(fr), len(fr)))
            f.write(fr)
            ihl = (pkt[0] & 0x0F) * 4
            bth = pkt[ihl + 8 : ihl + 20]
            op, pad = bth[0], (bth[1] >> 4) & 3
            pkey = struct.unpack("!H", bth[2:4])[0]
            dqp = (bth[5] << 16) | (bth[6] << 8) | bth[7]
            psn = (bth[9] << 16) | (bth[10] << 8) | bth[11]
            va, rkey, dmalen = struct.unpack("!QII", pkt[ihl + 20 : ihl + 36])
            has_imm = op in (0x2B, 0x0B)
            imm = struct.unpack("!I", pkt[ihl + 36 : ihl + 40])[0] if has_imm else None
            pay_off = ihl + (40 if has_imm else 36)
            wire_pay = len(pkt) - pay_off - 4
            masked = bytearray(b"\xff" * 8) + bytearray(pkt[:-4])
            masked[8 + 1] = 0xFF
            masked[8 + 8] = 0xFF
            masked[8 + 10] = 0xFF
            masked[8 + 11] = 0xFF
            masked[8 + ihl + 6] = 0xFF
            masked[8 + ihl + 7] = 0xFF
            masked[8 + ihl + 8 + 4] = 0xFF
            calc = zlib.crc32(bytes(masked)) & 0xFFFFFFFF
            wire = struct.unpack("<I", pkt[-4:])[0]
            ok = (pkey == 0xFFFF and dqp == 0x1234 and rkey == 0xDEADBEEF
                  and wire_pay % 4 == 0 and wire_pay - pad == dmalen and calc == wire)
            if ok:
                verified += 1
            op_s = {0x2A: "UC_WRITE_ONLY", 0x2B: "UC_WRITE_IMM", 0x0A: "RC_WRITE_ONLY", 0x0B: "RC_WRITE_IMM"}.get(op, hex(op))
            imm_s = f"0x{imm:08x}" if imm is not None else "    -     "
            src_ip = socket.inet_ntoa(pkt[12:16])
            lines.append(
                f"PKT[{idx}] src={src_ip} {op_s:13s} QP=0x{dqp:06x} PSN=0x{psn:06x} "
                f"VA=0x{va:06x} DMALen={dmalen:4d} Pad={pad} Imm={imm_s} ICRC=0x{wire:08x} [{'OK' if ok else 'FAIL'}]"
            )
    return {"pcap": str(pcap_path), "pkts": len(raw_pkts), "verified": verified, "lines": lines, "mcu_raw": mcu}


def _run_dlpack(s: serial.Serial, ip: str, frames: int = 20) -> dict:
    _drain(s)
    _send_trigger(ip, f"SENSOR:{frames}:15:1200", local_port=DATA_PORT)
    env = os.environ.copy()
    env["PYTHONPATH"] = str(REPO_ROOT / "python")
    env["HML_PY_BRIDGE_LIB"] = str(PY_BRIDGE)
    cmd = [
        sys.executable, "-m", "host_mcu_lite",
        "--live", "--port", str(DATA_PORT),
        "--frames", str(frames), "--expect-bytes", "1024",
        "--timeout-ms", "15000", "--tier", "cpu",
    ]
    proc = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=25)
    mcu = _read_line(s, "SENSOR_DONE", timeout=15.0)
    summary = next((l.strip() for l in proc.stdout.splitlines() if "PASS:" in l or "FAIL" in l), proc.stdout.strip())
    return {"rc": proc.returncode, "summary": summary, "stderr": proc.stderr.strip(), "mcu_raw": mcu}


def _run_imu_capture(
    s: serial.Serial, ip: str, frames: int, samples_per_frame: int, out_bin: pathlib.Path, out_json: pathlib.Path
) -> dict:
    frame_size = samples_per_frame * 6 * 4
    out_bin.parent.mkdir(parents=True, exist_ok=True)
    _drain(s)
    _send_trigger(ip, f"IMU:{frames}:{samples_per_frame}:1200", local_port=DATA_PORT)
    cmd = [
        str(HML_HOST), "--port", str(DATA_PORT),
        "--frames", str(frames), "--max-frame", str(max(65536, frame_size * 2)),
        "--dump", str(out_bin),
    ]
    rc, out, err, to, cpu_s, rss_kb = _run_with_rusage(cmd, 30.0)
    mcu = _parse_mcu_line(_read_line(s, "IMU_DONE", timeout=20.0))
    combined = out + "\n" + err
    m_re = re.search(
        r"reasm frames_ok=(\d+) frames_dropped=(\d+) frags_recv=(\d+) gaps=(\d+) crc_fail=(\d+) proto_fail=(\d+)",
        combined,
    )
    ok = int(m_re.group(1)) if m_re else 0
    raw = out_bin.read_bytes() if out_bin.exists() else b""
    n_floats = len(raw) // 4
    n_samples = n_floats // 6
    vals = struct.unpack(f"<{n_samples * 6}f", raw[: n_samples * 24]) if n_samples else ()
    m_t = re.search(r"temp_c=([-0-9.]+)", mcu["raw"])
    m_h = re.search(r"rh_pct=([-0-9.]+)", mcu["raw"])
    m_i2c = re.search(r"i2c_err=(\d+)", mcu["raw"])
    stats: dict = {}
    if n_samples:
        axes = [vals[i::6] for i in range(6)]
        names = ("ax_g", "ay_g", "az_g", "gx_dps", "gy_dps", "gz_dps")
        for nm, arr in zip(names, axes):
            mean = sum(arr) / len(arr)
            var = sum((x - mean) ** 2 for x in arr) / len(arr)
            stats[nm] = {"mean": round(mean, 4), "std": round(math.sqrt(var), 4),
                         "min": round(min(arr), 4), "max": round(max(arr), 4)}
        mags = [math.sqrt(a * a + b * b + c * c) for a, b, c in zip(axes[0], axes[1], axes[2])]
        mm = sum(mags) / len(mags)
        mv = sum((x - mm) ** 2 for x in mags) / len(mags)
        stats["accel_mag_g"] = {"mean": round(mm, 4), "std": round(math.sqrt(mv), 4),
                                "min": round(min(mags), 4), "max": round(max(mags), 4)}
    meta = {
        "board": "STMicroelectronics B-L475E-IOT01A",
        "mcu": "STM32L475VGT6 (ARM Cortex-M4F @ 80 MHz)",
        "imu_sensor": "LSM6DSL (I2C2 0x6A, 416 Hz, +/-2g, +/-250 dps)",
        "env_sensor": "HTS221 (I2C2 0x5F, factory-calibrated)",
        "wifi_module": "ISM43362-M3G-L44-SPI (C3.5.2.5.STM, SPI3 20 MHz)",
        "frames_ok": ok,
        "expected_frames": frames,
        "samples_per_frame": samples_per_frame,
        "frame_bytes": frame_size,
        "total_samples": n_samples,
        "total_bytes": len(raw),
        "frags_recv": int(m_re.group(3)) if m_re else 0,
        "gaps": int(m_re.group(4)) if m_re else 0,
        "crc_fail": int(m_re.group(5)) if m_re else 0,
        "proto_fail": int(m_re.group(6)) if m_re else 0,
        "i2c_err": int(m_i2c.group(1)) if m_i2c else 0,
        "temp_c": float(m_t.group(1)) if m_t else None,
        "rh_pct": float(m_h.group(1)) if m_h else None,
        "mcu_ms": mcu.get("ms", 0),
        "tx_kbs": mcu.get("tx_kbs", 0.0),
        "stats": stats,
        "mcu_raw": mcu["raw"],
        "format": "little-endian float32[frames, samples_per_frame, 6] = [ax_g, ay_g, az_g, gx_dps, gy_dps, gz_dps]",
    }
    out_json.write_text(json.dumps(meta, indent=2) + "\n")
    return meta


def _run_imu_dlpack(s: serial.Serial, ip: str, frames: int = 20, samples_per_frame: int = 64) -> dict:
    frame_size = samples_per_frame * 6 * 4
    _drain(s)
    _send_trigger(ip, f"IMU:{frames}:{samples_per_frame}:1200", local_port=DATA_PORT)
    env = os.environ.copy()
    env["PYTHONPATH"] = str(REPO_ROOT / "python")
    env["HML_PY_BRIDGE_LIB"] = str(PY_BRIDGE)
    cmd = [
        sys.executable, "-m", "host_mcu_lite",
        "--live", "--port", str(DATA_PORT),
        "--frames", str(frames), "--expect-bytes", str(frame_size),
        "--timeout-ms", "15000", "--tier", "cpu",
    ]
    proc = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=25)
    mcu = _read_line(s, "IMU_DONE", timeout=15.0)
    summary = next((l.strip() for l in proc.stdout.splitlines() if "PASS:" in l or "FAIL" in l), proc.stdout.strip())
    return {"rc": proc.returncode, "summary": summary, "stderr": proc.stderr.strip(), "mcu_raw": mcu}


def _run_reboot_recovery(s: serial.Serial, ip: str, ssid: str, pw: str) -> dict:
    cmd = [str(HML_HOST), "--port", str(DATA_PORT), "--frames", "40", "--max-frame", "65536"]
    _drain(s)
    _send_trigger(ip, "HML:20:1024:10:1200:0", local_port=DATA_PORT)
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    dest = _read_line(s, "DEST ", timeout=8.0)
    m_d = re.search(r"DEST (\S+) (\d+)", dest)
    nat_ip, nat_port = (m_d.group(1), int(m_d.group(2))) if m_d else ("", 0)
    done1 = _read_line(s, "HML_DONE", timeout=15.0)

    # Real hardware NVIC_SystemReset() while hml_host stays alive on 55101!
    _drain(s)
    s.write(b"REBOOT\r\n")
    time.sleep(2.5)
    _drain(s)
    out = _cmd(s, f"WIFI {ssid}\t{pw}", "WIFI_OK", timeout=25.0)
    rejoined = "WIFI_OK" in out
    done2 = "SKIPPED"
    if rejoined and nat_ip and nat_port:
        _drain(s)
        s.write(f"DIRECT_HML {nat_ip} {nat_port} 20 1024 10 0\r\n".encode())
        done2 = _read_line(s, "HML_DONE", timeout=20.0)

    timed_out = False
    try:
        out_h, err_h = proc.communicate(timeout=10.0)
    except subprocess.TimeoutExpired:
        timed_out = True
        proc.send_signal(2)
        out_h, err_h = proc.communicate(timeout=3.0)
    combined = out_h + "\n" + err_h
    m_re = re.search(
        r"reasm frames_ok=(\d+) frames_dropped=(\d+) frags_recv=(\d+) gaps=(\d+) crc_fail=(\d+) proto_fail=(\d+)",
        combined,
    )
    return {
        "nat": f"{nat_ip}:{nat_port}",
        "rejoined": rejoined,
        "timed_out": timed_out,
        "frames_ok": int(m_re.group(1)) if m_re else 0,
        "frames_dropped": int(m_re.group(2)) if m_re else 0,
        "frags_recv": int(m_re.group(3)) if m_re else 0,
        "gaps": int(m_re.group(4)) if m_re else 0,
        "crc_fail": int(m_re.group(5)) if m_re else 0,
        "proto_fail": int(m_re.group(6)) if m_re else 0,
        "done1": done1,
        "done2": done2,
    }


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="/dev/ttyACM0")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--flash", action="store_true")
    ap.add_argument("--mount", default="/run/media/vboxuser/DIS_L4IOT")
    ap.add_argument("--connect-wifi", action="store_true")
    ap.add_argument("--spi-br", type=int, default=None, help="SPI3 BR bits (1=20MHz, 2=10MHz, 3=5MHz)")
    ap.add_argument("--full", action="store_true")
    ap.add_argument("--imu-capture", action="store_true", help="Capture live physical LSM6DSL IMU frames over Wi-Fi")
    ap.add_argument("--imu-frames", type=int, default=30)
    ap.add_argument("--imu-samples", type=int, default=64)
    ap.add_argument("--json-out", default="/tmp/stm32l475_bench_results.json")
    args = ap.parse_args()

    if args.flash:
        print(f"Flashing {BIN_PATH} -> {args.mount} ...", flush=True)
        shutil.copy2(BIN_PATH, pathlib.Path(args.mount) / BIN_PATH.name)
        os.sync()
        time.sleep(5.0)

    s = serial.Serial(args.port, args.baud, timeout=0.2)
    time.sleep(0.2)
    _drain(s)

    if args.spi_br is not None:
        print(_cmd(s, f"SPI {args.spi_br}", "SPI_OK", timeout=3.0).strip(), flush=True)

    info = _cmd(s, "INFO", "INFO ", timeout=4.0).strip()
    print(info, flush=True)

    m_ip = re.search(r"ip=(\d+\.\d+\.\d+\.\d+)", info)
    ip = m_ip.group(1) if m_ip else "0.0.0.0"
    ssid = os.environ.get("STM32_WIFI_SSID", "")
    pw = os.environ.get("STM32_WIFI_PASS", "")
    if args.connect_wifi or ip == "0.0.0.0":
        if not ssid:
            print("ERROR: STM32_WIFI_SSID required to join Wi-Fi", file=sys.stderr)
            return 2
        out = _cmd(s, f"WIFI {ssid}\t{pw}", "WIFI_OK", timeout=25.0)
        print(out.strip(), flush=True)
        m_ip = re.search(r"ip=(\d+\.\d+\.\d+\.\d+)", out)
        if not m_ip:
            return 1
        ip = m_ip.group(1)

    results: dict = {"info": info, "ip": ip, "spi_br": args.spi_br}

    if args.imu_capture:
        data_dir = SCRIPT_DIR / "data"
        bin_p = data_dir / "stm32_lsm6dsl_capture.bin"
        meta_p = data_dir / "stm32_lsm6dsl_capture.json"
        print(f"\n{_bar(20)} Live IMU_TEST (I2C2 LSM6DSL + HTS221)", flush=True)
        print(_cmd(s, "IMU_TEST", "IMU_SAMPLE[4]", timeout=5.0).strip(), flush=True)
        print(f"\n{_bar(50)} Streaming {args.imu_frames} x {args.imu_samples} real LSM6DSL samples -> C11 hml_host", flush=True)
        meta = _run_imu_capture(s, ip, args.imu_frames, args.imu_samples, bin_p, meta_p)
        print(json.dumps(meta, indent=2), flush=True)
        print(f"\n{_bar(80)} Streaming 20 live LSM6DSL frames -> Python HmlDLPackReceiver --live", flush=True)
        dlp = _run_imu_dlpack(s, ip, frames=20, samples_per_frame=args.imu_samples)
        print("  IMU DLPack:", dlp["summary"], flush=True)
        meta["dlpack_live"] = dlp
        meta_p.write_text(json.dumps(meta, indent=2) + "\n")
        print(f"\n{_bar(100)} IMU capture saved to {bin_p} and {meta_p}", flush=True)
        s.close()
        return 0 if (meta["frames_ok"] == args.imu_frames and meta["crc_fail"] == 0 and dlp["rc"] == 0) else 1

    # Suite A: On-silicon Cortex-M4F CRC / Header / RoCEv2 DWT microbenchmarks
    print(f"\n{_bar(5)} Suite A: Cortex-M4F 80 MHz DWT microbenchmarks", flush=True)
    crc_out = _cmd(s, "CRC", "CRC_ROCE", timeout=5.0).strip()
    print(crc_out, flush=True)
    results["crc_bench"] = crc_out

    # Ping check
    pong = _send_trigger(ip, "PING", local_port=DATA_PORT, expect_pong=True)
    print(f"UDP PING -> {pong!r}", flush=True)
    results["pong"] = pong

    # Suite B: Live Sensor E2E (C11 hml_host + Python DLPack)
    print(f"\n{_bar(15)} Suite B: Live Sensor E2E (C11 hml_host + Python DLPack)", flush=True)
    with tempfile.NamedTemporaryFile(suffix=".bin", delete=False) as tf:
        dump_p = pathlib.Path(tf.name)
    try:
        r_sens = _run_hml(s, ip, 20, 1024, 15, sensor=True, dump_path=dump_p, max_s=20.0)
        ok_w, max_err, peak = _verify_sensor_dump(dump_p, 20)
        r_sens["waveform_ok"] = ok_w
        r_sens["max_abs_err"] = round(max_err, 6)
        r_sens["anom_peak"] = round(peak, 3)
        print("  SENSOR C11:", r_sens["frames_ok"], "/20", f"err={r_sens['max_abs_err']} peak={r_sens['anom_peak']} tx={r_sens['tx_kbs']}KB/s gaps={r_sens['gaps']} crc={r_sens['crc_fail']}", flush=True)
        results["sensor_c11"] = r_sens
    finally:
        dump_p.unlink(missing_ok=True)

    r_dlp = _run_dlpack(s, ip, frames=20)
    print("  SENSOR DLPack:", r_dlp["summary"], flush=True)
    results["sensor_dlpack"] = r_dlp

    # Suite C: T0 HML v1 UDP vs. Plain Raw UDP Sweep
    sweep_plan = (
        [
            ("HML", 1024, 250, 0),
            ("RAW", 1024, 250, 0),
            ("HML", 4096, 150, 20),
            ("HML", 4096, 150, 10),
            ("HML", 4096, 150, 5),
            ("HML", 4096, 150, 2),
            ("HML", 4096, 150, 0),
            ("RAW", 4096, 150, 10),
            ("RAW", 4096, 150, 0),
            ("HML", 9000, 80, 20),
            ("HML", 9000, 80, 10),
            ("HML", 9000, 80, 0),
            ("RAW", 9000, 80, 20),
            ("RAW", 9000, 80, 0),
        ]
        if args.full
        else [
            ("HML", 1024, 60, 0),
            ("RAW", 1024, 60, 0),
            ("HML", 4096, 40, 0),
            ("RAW", 4096, 40, 0),
        ]
    )
    results["t0_sweep"] = []
    for idx, (mode, fsz, nfr, sl) in enumerate(sweep_plan, 1):
        pct = 20 + int(30 * idx / len(sweep_plan))
        print(f"\n{_bar(pct)} Suite C [{idx}/{len(sweep_plan)}]: {mode} {fsz}B x {nfr} sl={sl}ms", flush=True)
        if mode == "HML":
            r = _run_hml(s, ip, nfr, fsz, sl)
            print(f"  {r['frames_ok']}/{nfr} loss={r['loss_pct']}% rx={r['rx_kbs']}KB/s tx={r['tx_kbs']}KB/s {r['pps']}pps {r['wire_mbps']}Mbps cpu={r['cpu_pct']}% gaps={r['gaps']} crc={r['crc_fail']} proto={r['proto_fail']} ret={r['retries']}", flush=True)
        else:
            r = _run_raw(s, ip, nfr, fsz, sl)
            print(f"  {r['frames_ok']}/{nfr} loss={r['loss_pct']}% rx={r['rx_kbs']}KB/s tx={r['tx_kbs']}KB/s {r['pps']}pps {r['wire_mbps']}Mbps ret={r['retries']}", flush=True)
        results["t0_sweep"].append(r)

    # Suite D: Sustained T0 HML v1 & Raw UDP Soaks
    if args.full:
        print(f"\n{_bar(55)} Suite D [1/2]: HML_SOAK 4096B x 1500 sl=0ms", flush=True)
        r_hs = _run_hml(s, ip, 1500, 4096, 0, max_s=240.0)
        print(f"  HML_SOAK: {r_hs['frames_ok']}/1500 loss={r_hs['loss_pct']}% rx={r_hs['rx_kbs']}KB/s {r_hs['pps']}pps {r_hs['wire_mbps']}Mbps cpu={r_hs['cpu_pct']}% rss={r_hs['rss_kb']}KB gaps={r_hs['gaps']} crc={r_hs['crc_fail']} proto={r_hs['proto_fail']} ret={r_hs['retries']} err={r_hs['errs']}", flush=True)
        results["hml_soak"] = r_hs

        print(f"\n{_bar(65)} Suite D [2/2]: RAW_SOAK 4096B x 1500 sl=0ms", flush=True)
        r_rs = _run_raw(s, ip, 1500, 4096, 0)
        print(f"  RAW_SOAK: {r_rs['frames_ok']}/1500 loss={r_rs['loss_pct']}% rx={r_rs['rx_kbs']}KB/s {r_rs['pps']}pps {r_rs['wire_mbps']}Mbps ret={r_rs['retries']} err={r_rs['errs']}", flush=True)
        results["raw_soak"] = r_rs

    # Suite E: T1a IBTA Annex A17 RoCEv2 PCAP + Full Sweep + Sustained Soak
    print(f"\n{_bar(70)} Suite E: RoCEv2 PCAP capture & independent ICRC check", flush=True)
    r_pcap = _run_roce_pcap(s, ip, pathlib.Path("/tmp/stm32l475_roce_live.pcap"))
    print(f"  PCAP verified {r_pcap['verified']}/{r_pcap['pkts']} -> {r_pcap['pcap']}", flush=True)
    for ln in r_pcap["lines"]:
        print("   ", ln, flush=True)
    results["roce_pcap"] = r_pcap

    roce_plan = (
        [
            (2501, 1024, 100, 0),
            (4096, 1024, 150, 10),
            (4096, 1024, 150, 5),
            (4096, 1024, 150, 0),
            (9000, 1024, 80, 10),
            (9000, 1024, 80, 0),
        ]
        if args.full
        else [(2501, 1024, 40, 0), (4096, 1024, 40, 0)]
    )
    results["roce_sweep"] = []
    for idx, (fsz, pmtu, nfr, sl) in enumerate(roce_plan, 1):
        pct = 72 + int(18 * idx / len(roce_plan))
        print(f"\n{_bar(pct)} Suite E [{idx}/{len(roce_plan)}]: ROCE {fsz}B pmtu={pmtu} x {nfr} sl={sl}ms", flush=True)
        r = _run_roce(s, ip, nfr, fsz, pmtu, sl, max_s=180.0)
        print(f"  {r['frames_ok']}/{nfr} loss={r['loss_pct']}% pkts={r['pkts']}/{r['expected_pkts']} rx={r['rx_kbs']}KB/s tx={r['tx_kbs']}KB/s {r['pps']}pps {r['wire_mbps']}Mbps cpu={r['cpu_pct']}% icrc={r['icrc_err']} proto={r['proto_err']} gaps={r['psn_gaps']} bad_crc={r['bad_crc']} ret={r['retries']}", flush=True)
        results["roce_sweep"].append(r)

    if args.full:
        print(f"\n{_bar(92)} Suite E Soak: ROCE_SOAK 4096B pmtu=1024 x 1000 sl=0ms", flush=True)
        r_rsk = _run_roce(s, ip, 1000, 4096, 1024, 0, max_s=240.0)
        print(f"  ROCE_SOAK: {r_rsk['frames_ok']}/1000 loss={r_rsk['loss_pct']}% pkts={r_rsk['pkts']}/{r_rsk['expected_pkts']} rx={r_rsk['rx_kbs']}KB/s {r_rsk['pps']}pps {r_rsk['wire_mbps']}Mbps cpu={r_rsk['cpu_pct']}% rss={r_rsk['rss_kb']}KB icrc={r_rsk['icrc_err']} proto={r_rsk['proto_err']} gaps={r_rsk['psn_gaps']} bad_crc={r_rsk['bad_crc']} ret={r_rsk['retries']}", flush=True)
        results["roce_soak"] = r_rsk

    # Suite F: Real hardware NVIC_SystemReset() reboot recovery
    if ssid:
        print(f"\n{_bar(97)} Suite F: Hardware Reboot Recovery (NVIC_SystemReset)", flush=True)
        r_rb = _run_reboot_recovery(s, ip, ssid, pw)
        print(f"  REBOOT: {r_rb['frames_ok']}/40 rejoined={r_rb['rejoined']} drops={r_rb['frames_dropped']} gaps={r_rb['gaps']} crc={r_rb['crc_fail']} proto={r_rb['proto_fail']}", flush=True)
        results["reboot"] = r_rb

    pathlib.Path(args.json_out).write_text(json.dumps(results, indent=2))
    print(f"\n{_bar(100)} DONE — saved {args.json_out}", flush=True)
    s.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
