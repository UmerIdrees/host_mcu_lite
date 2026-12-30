#!/usr/bin/env python3
"""Host-side Wi-Fi benchmark harness for ESP-WROOM-32 (ESP-IDF v5.x + FreeRTOS + lwIP).

Drives the unmodified C11 host_mcu_lite core, protocol, T0 UDP, T1a RoCEv2, and
real ports/esp_idf/ running on physical ESP32 silicon over real 2.4 GHz Wi-Fi.

Wi-Fi credentials are read ONLY from ESP32_WIFI_SSID/ESP32_WIFI_PASS (or
STM32_WIFI_SSID/STM32_WIFI_PASS fallback) env vars at runtime — never hardcoded
or logged.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import pathlib
import re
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
HML_HOST = REPO_ROOT / "build" / "host" / "hml_host" / "hml_host"
HML_HOST_ROCE = REPO_ROOT / "build" / "host" / "roce_demux" / "hml_host_roce"
PY_BRIDGE = REPO_ROOT / "build" / "examples" / "holoscan_operator" / "libhml_py_bridge.so"
DEFAULT_JSON = SCRIPT_DIR / "data" / "esp32_wroom32_bench.json"

DATA_PORT = 55101
ROCE_PORT = 14791
TRIGGER_PORT = 55102


def _bar(pct: int, width: int = 20) -> str:
    pct = max(0, min(100, pct))
    filled = int(width * pct / 100)
    return "[" + ("#" * filled) + ("." * (width - filled)) + f"] {pct:3d}%"


def _drain(s: serial.Serial) -> None:
    while s.read(4096):
        pass


def _cmd(s: serial.Serial, line: str, expect: str | tuple[str, ...], timeout: float = 10.0) -> str:
    expects = (expect,) if isinstance(expect, str) else expect
    _drain(s)
    s.write((line + "\r\n").encode())
    deadline = time.time() + timeout
    buf = ""
    while time.time() < deadline:
        chunk = s.read(4096)
        if chunk:
            buf += chunk.decode(errors="replace")
            if any(tok in buf for tok in expects):
                break
        else:
            time.sleep(0.03)
    return buf


def _read_line(s: serial.Serial, prefix: str, timeout: float = 30.0) -> str:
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


def _parse_mcu_line(line: str) -> dict:
    d: dict = {"raw": line}
    for key in ("frames", "bytes", "dgrams", "pkts", "retries", "err", "heap_free", "min_heap", "stack_hwm"):
        m = re.search(rf"\b{key}=(\d+)", line)
        if m:
            d[key] = int(m.group(1))
    m_ms = re.search(r"\bms=([0-9.]+)", line)
    if m_ms:
        d["ms"] = float(m_ms.group(1))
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
    return max_err < 1e-3, round(max_err, 6), round(anom_peak, 3)


def _run_hml_burst(s: serial.Serial, ip: str, frames: int, fsz: int, sl_ms: int, timeout_s: float = 45.0) -> dict:
    frags_pf = (fsz + 1427) // 1428
    exp_dgrams = frames * frags_pf
    _drain(s)
    _send_trigger(ip, f"HML:{frames}:{fsz}:{sl_ms}:600", local_port=DATA_PORT)
    cmd = [str(HML_HOST), "--port", str(DATA_PORT), "--frames", str(frames), "--max-frame", "65536"]
    rc, out, err, to, cpu_s, rss_kb = _run_with_rusage(cmd, timeout_s)
    mcu = _parse_mcu_line(_read_line(s, "HML_DONE", timeout=20.0))
    combined = out + "\n" + err
    m_re = re.search(
        r"reasm frames_ok=(\d+) frames_dropped=(\d+) frags_recv=(\d+) gaps=(\d+) crc_fail=(\d+) proto_fail=(\d+)",
        combined,
    )
    ok = int(m_re.group(1)) if m_re else 0
    frags = int(m_re.group(3)) if m_re else 0
    mcu_s = max(0.001, mcu.get("ms", 1.0) / 1000.0)
    hbytes = ok * fsz
    wire_bytes = frags * (28 + 2 + 28 + 14) + hbytes
    return {
        "mode": "HML", "frames": frames, "frame_size": fsz, "sleep_ms": sl_ms,
        "frames_ok": ok, "loss_pct": round(100.0 * (frames - ok) / frames, 2),
        "frags_recv": frags, "expected_frags": exp_dgrams,
        "gaps": int(m_re.group(4)) if m_re else -1,
        "crc_fail": int(m_re.group(5)) if m_re else -1,
        "proto_fail": int(m_re.group(6)) if m_re else -1,
        "rx_kbs": round((hbytes / 1024.0) / mcu_s, 2),
        "tx_kbs": mcu.get("tx_kbs", 0.0),
        "pps": round(frags / mcu_s, 1),
        "wire_mbps": round((wire_bytes * 8.0) / mcu_s / 1e6, 3),
        "cpu_pct": round(100.0 * cpu_s / mcu_s, 2),
        "rss_kb": rss_kb,
        "mcu_ms": mcu.get("ms", 0.0),
        "retries": mcu.get("retries", 0),
        "errs": mcu.get("err", 0),
        "heap_free": mcu.get("heap_free", 0),
        "min_heap": mcu.get("min_heap", 0),
        "stack_hwm": mcu.get("stack_hwm", 0),
        "timed_out": to,
    }


def _run_raw_burst(s: serial.Serial, ip: str, frames: int, fsz: int, sl_ms: int, timeout_s: float = 45.0) -> dict:
    frags_pf = (fsz + 1427) // 1428
    exp_dgrams = frames * frags_pf
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    u.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    u.bind(("0.0.0.0", DATA_PORT))
    u.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 * 1024 * 1024)
    _drain(s)
    u.sendto(f"RAW:{frames}:{fsz}:{sl_ms}:600".encode(), (ip, TRIGGER_PORT))
    seen: dict[int, set[int]] = {}
    dgrams = 0
    payload_bytes = 0
    deadline = time.monotonic() + timeout_s
    u.settimeout(2.5)
    while dgrams < exp_dgrams and time.monotonic() < deadline:
        try:
            d, _ = u.recvfrom(2048)
        except socket.timeout:
            if dgrams > 0:
                break
            continue
        if len(d) >= 8:
            fno, fidx = struct.unpack_from("!II", d, 0)
            seen.setdefault(fno, set()).add(fidx)
            dgrams += 1
            payload_bytes += len(d) - 8
            u.settimeout(1.5)
    u.close()
    mcu = _parse_mcu_line(_read_line(s, "RAW_DONE", timeout=20.0))
    ok = sum(1 for sset in seen.values() if len(sset) == frags_pf)
    mcu_s = max(0.001, mcu.get("ms", 1.0) / 1000.0)
    wire_bytes = payload_bytes + dgrams * (8 + 28 + 14)
    return {
        "mode": "RAW", "frames": frames, "frame_size": fsz, "sleep_ms": sl_ms,
        "frames_ok": ok, "loss_pct": round(100.0 * (frames - ok) / frames, 2),
        "frags_recv": dgrams, "expected_frags": exp_dgrams,
        "rx_kbs": round((payload_bytes / 1024.0) / mcu_s, 2),
        "tx_kbs": mcu.get("tx_kbs", 0.0),
        "pps": round(dgrams / mcu_s, 1),
        "wire_mbps": round((wire_bytes * 8.0) / mcu_s / 1e6, 3),
        "mcu_ms": mcu.get("ms", 0.0),
        "retries": mcu.get("retries", 0),
        "errs": mcu.get("err", 0),
        "heap_free": mcu.get("heap_free", 0),
        "min_heap": mcu.get("min_heap", 0),
        "stack_hwm": mcu.get("stack_hwm", 0),
    }


def _run_roce_burst(s: serial.Serial, ip: str, frames: int, fsz: int, pmtu: int, sl_ms: int, timeout_s: float = 45.0) -> dict:
    exp_pkts = frames * ((fsz + pmtu - 1) // pmtu + 1)
    _drain(s)
    _send_trigger(ip, f"ROCE:{frames}:{fsz}:{pmtu}:{sl_ms}:600", local_port=ROCE_PORT)
    cmd = [
        str(HML_HOST_ROCE), "--port", str(ROCE_PORT),
        "--frames", str(frames), "--frame-size", str(fsz),
        "--qp", "0x1234", "--rkey", "0xdeadbeef", "--window-base", "0x100000",
        "--verbose",
    ]
    rc, out, err, to, cpu_s, rss_kb = _run_with_rusage(cmd, timeout_s)
    mcu = _parse_mcu_line(_read_line(s, "ROCE_DONE", timeout=20.0))
    combined = out + "\n" + err
    m_st = re.search(
        r"stats pkts=(\d+) icrc_err=(\d+) writes=(\d+) bytes=(\d+) eof_frames=(\d+) psn_gaps=(\d+) proto_err=(\d+) meta_drops=(\d+)",
        combined,
    )
    m_ho = re.search(
        r"host frames=(\d+) bytes=(\d+) bad_len=(\d+) bad_crc=(\d+)",
        combined,
    )
    ok = int(m_ho.group(1)) if m_ho else 0
    hbytes = int(m_ho.group(2)) if m_ho else 0
    pkts = int(m_st.group(1)) if m_st else 0
    mcu_s = max(0.001, mcu.get("ms", 1.0) / 1000.0)
    wire_bytes = hbytes + pkts * (60 + 28 + 14)
    return {
        "mode": "ROCE", "frames": frames, "frame_size": fsz, "pmtu": pmtu, "sleep_ms": sl_ms,
        "frames_ok": ok, "loss_pct": round(100.0 * (frames - ok) / frames, 2),
        "pkts": pkts, "expected_pkts": exp_pkts,
        "icrc_err": int(m_st.group(2)) if m_st else -1,
        "psn_gaps": int(m_st.group(6)) if m_st else -1,
        "proto_err": int(m_st.group(7)) if m_st else -1,
        "bad_len": int(m_ho.group(3)) if m_ho else -1,
        "bad_crc": int(m_ho.group(4)) if m_ho else -1,
        "rx_kbs": round((hbytes / 1024.0) / mcu_s, 2),
        "tx_kbs": mcu.get("tx_kbs", 0.0),
        "pps": round(pkts / mcu_s, 1),
        "wire_mbps": round((wire_bytes * 8.0) / mcu_s / 1e6, 3),
        "cpu_pct": round(100.0 * cpu_s / mcu_s, 2),
        "rss_kb": rss_kb,
        "mcu_ms": mcu.get("ms", 0.0),
        "retries": mcu.get("retries", 0),
        "errs": mcu.get("err", 0),
        "heap_free": mcu.get("heap_free", 0),
        "min_heap": mcu.get("min_heap", 0),
        "stack_hwm": mcu.get("stack_hwm", 0),
        "timed_out": to,
    }


def _run_roce_pcap(s: serial.Serial, ip: str, pcap_path: pathlib.Path) -> dict:
    frames, fsz, pmtu = 2, 2501, 1024
    exp_pkts = frames * ((fsz + pmtu - 1) // pmtu + 1)
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    u.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    u.bind(("0.0.0.0", ROCE_PORT))
    _drain(s)
    u.sendto(f"ROCE:{frames}:{fsz}:{pmtu}:10:600".encode(), (ip, TRIGGER_PORT))
    u.settimeout(5.0)
    raw_pkts: list[bytes] = []
    while len(raw_pkts) < exp_pkts:
        try:
            d, _ = u.recvfrom(2048)
        except socket.timeout:
            break
        raw_pkts.append(d)
        u.settimeout(1.5)
    u.close()
    _ = _read_line(s, "ROCE_DONE", timeout=15.0)
    eth_hdr = b"\x00\x11\x22\x33\x44\x55\x30\xae\xa4\x00\x00\x01\x08\x00"
    now = time.time()
    verified = 0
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
            _va, rkey, dmalen = struct.unpack("!QII", pkt[ihl + 20 : ihl + 36])
            has_imm = op in (0x2B, 0x0B)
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
            if pkey == 0xFFFF and dqp == 0x1234 and rkey == 0xDEADBEEF and wire_pay % 4 == 0 and wire_pay - pad == dmalen and calc == wire:
                verified += 1
    return {"pkts": len(raw_pkts), "verified": verified}


def _run_sensor_e2e(s: serial.Serial, ip: str, frames: int = 20) -> dict:
    with tempfile.NamedTemporaryFile(suffix=".bin", delete=False) as tf:
        dump_path = pathlib.Path(tf.name)
    try:
        _drain(s)
        _send_trigger(ip, f"SENSOR:{frames}:10:600", local_port=DATA_PORT)
        cmd = [str(HML_HOST), "--port", str(DATA_PORT), "--frames", str(frames), "--max-frame", "65536", "--dump", str(dump_path)]
        rc, out, err, _to, _cpu, _rss = _run_with_rusage(cmd, 25.0)
        mcu = _parse_mcu_line(_read_line(s, "SENSOR_DONE", timeout=15.0))
        wf_ok, max_err, anom_peak = _verify_sensor_dump(dump_path, frames)
        m_re = re.search(r"reasm frames_ok=(\d+) frames_dropped=(\d+) frags_recv=(\d+) gaps=(\d+) crc_fail=(\d+) proto_fail=(\d+)", out + "\n" + err)
        return {
            "frames_ok": int(m_re.group(1)) if m_re else 0,
            "gaps": int(m_re.group(4)) if m_re else -1,
            "crc_fail": int(m_re.group(5)) if m_re else -1,
            "waveform_ok": wf_ok,
            "max_abs_err": max_err,
            "anom_peak": anom_peak,
            "tx_kbs": mcu.get("tx_kbs", 0.0),
        }
    finally:
        dump_path.unlink(missing_ok=True)


def _run_dlpack(s: serial.Serial, ip: str, frames: int = 20) -> dict:
    _drain(s)
    _send_trigger(ip, f"SENSOR:{frames}:10:600", local_port=DATA_PORT)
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
    _ = _read_line(s, "SENSOR_DONE", timeout=15.0)
    summary = next((l.strip() for l in proc.stdout.splitlines() if "PASS:" in l or "FAIL" in l), proc.stdout.strip())
    return {"rc": proc.returncode, "summary": summary}


def _detect_host_ip_for(peer_ip: str) -> str:
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        u.connect((peer_ip, TRIGGER_PORT))
        return u.getsockname()[0]
    finally:
        u.close()


def _run_reboot_recovery(s: serial.Serial, ip: str, ssid: str, pw: str) -> dict:
    """Send 20 frames -> esp_restart() -> rejoin Wi-Fi -> send 20 more into ONE hml_host."""
    # Hole-punch DATA_PORT -> ESP32:TRIGGER_PORT and learn the NAT-mapped peer IP:port.
    _drain(s)
    pong = _send_trigger(ip, "PING", local_port=DATA_PORT, expect_pong=True)
    dest_line = _read_line(s, "DEST ", timeout=5.0)
    m_dest = re.search(r"DEST ([0-9.]+) (\d+)", dest_line)
    if m_dest:
        peer_ip, peer_port = m_dest.group(1), int(m_dest.group(2))
    else:
        peer_ip, peer_port = _detect_host_ip_for(ip), DATA_PORT

    proc = subprocess.Popen(
        [str(HML_HOST), "--port", str(DATA_PORT), "--frames", "40", "--max-frame", "65536"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    time.sleep(0.3)
    _drain(s)
    s.write(f"DIRECT_HML {peer_ip} {peer_port} 20 1024 10\r\n".encode())
    m1 = _read_line(s, "HML_DONE", timeout=15.0)
    time.sleep(0.3)
    _drain(s)
    s.write(b"REBOOT\r\n")
    _ = _read_line(s, "ESP32_HML_READY", timeout=15.0)
    j = _cmd(s, f"WIFI {ssid}\t{pw}", ("WIFI_OK", "WIFI_FAIL"), timeout=25.0)
    rejoined = "WIFI_OK" in j
    if rejoined:
        s.write(f"DIRECT_HML {peer_ip} {peer_port} 20 1024 10\r\n".encode())
        m2 = _read_line(s, "HML_DONE", timeout=15.0)
    else:
        m2 = "REJOIN_FAIL"
    try:
        out, err = proc.communicate(timeout=6.0)
    except subprocess.TimeoutExpired:
        proc.send_signal(2)
        out, err = proc.communicate(timeout=4.0)
    m_re = re.search(r"reasm frames_ok=(\d+) frames_dropped=(\d+) frags_recv=(\d+) gaps=(\d+) crc_fail=(\d+) proto_fail=(\d+)", out + "\n" + err)
    return {
        "rejoined": rejoined,
        "pong": pong.strip(),
        "frames_ok": int(m_re.group(1)) if m_re else 0,
        "expected": 40,
        "gaps": int(m_re.group(4)) if m_re else -1,
        "crc_fail": int(m_re.group(5)) if m_re else -1,
        "proto_fail": int(m_re.group(6)) if m_re else -1,
        "phase1_raw": m1,
        "phase2_raw": m2,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="ESP-WROOM-32 live Wi-Fi benchmark harness")
    ap.add_argument("--port", default="/dev/ttyACM0")
    ap.add_argument("--connect-wifi", action="store_true")
    ap.add_argument("--full", action="store_true")
    ap.add_argument("--out-json", default=str(DEFAULT_JSON))
    args = ap.parse_args()

    ssid = os.environ.get("ESP32_WIFI_SSID") or os.environ.get("STM32_WIFI_SSID", "")
    pw = os.environ.get("ESP32_WIFI_PASS") or os.environ.get("STM32_WIFI_PASS", "")

    results: dict = {
        "board": "ESP-WROOM-32 (Xtensa LX6 dual-core @ 240 MHz, ESP-IDF v5.5.7)",
        "timestamp_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
    }

    with serial.Serial(args.port, 115200, timeout=0.2) as s:
        print(f"{_bar(5)} Suite A: INFO + 240 MHz Xtensa LX6 CRC/RoCE microbenchmarks...")
        info = _cmd(s, "INFO", "INFO ", timeout=5.0)
        crc = _cmd(s, "CRC", "CRC_ROCE", timeout=10.0)
        results["info"] = next((l.strip() for l in info.splitlines() if l.strip().startswith("INFO ")), "")
        results["crc_lines"] = [l.strip() for l in crc.splitlines() if l.strip().startswith("CRC_")]
        print("  ", results["info"])
        for ln in results["crc_lines"]:
            print("  ", ln)

        m_ip = re.search(r"ip=([0-9.]+)", results["info"])
        ip = m_ip.group(1) if m_ip and m_ip.group(1) != "0.0.0.0" else ""
        if not ip and args.connect_wifi:
            if not ssid:
                raise RuntimeError("Set ESP32_WIFI_SSID / ESP32_WIFI_PASS (or STM32_WIFI_SSID / STM32_WIFI_PASS)")
            j = _cmd(s, f"WIFI {ssid}\t{pw}", ("WIFI_OK", "WIFI_FAIL"), timeout=30.0)
            m_ok = re.search(r"WIFI_OK ip=([0-9.]+)", j)
            if not m_ok:
                raise RuntimeError(f"Wi-Fi join failed (tail={j[-160:]!r})")
            ip = m_ok.group(1)
        if not ip:
            raise RuntimeError("ESP32 not on Wi-Fi; pass --connect-wifi")
        results["device_ip"] = ip
        pong = _send_trigger(ip, "PING", local_port=DATA_PORT, expect_pong=True)
        print(f"  Wi-Fi ready @ {ip} | PING -> {pong!r}")

        print(f"{_bar(20)} Suite B: Sensor E2E (C11 hml_host + Python HmlDLPackReceiver)...")
        results["sensor_e2e"] = _run_sensor_e2e(s, ip, frames=20)
        results["dlpack_live"] = _run_dlpack(s, ip, frames=20)
        print("   sensor_e2e :", results["sensor_e2e"])
        print("   dlpack_live:", results["dlpack_live"])

        if args.full:
            print(f"{_bar(35)} Suite C: T0 HML v1 vs Raw UDP bursts & 1,500-frame soak...")
            t0_runs = []
            for label, fn in [
                ("HML 1024 sl=0", lambda: _run_hml_burst(s, ip, 250, 1024, 0)),
                ("RAW 1024 sl=0", lambda: _run_raw_burst(s, ip, 250, 1024, 0)),
                ("HML 4096 sl=10", lambda: _run_hml_burst(s, ip, 150, 4096, 10)),
                ("HML 4096 sl=2", lambda: _run_hml_burst(s, ip, 150, 4096, 2)),
                ("HML 4096 sl=0", lambda: _run_hml_burst(s, ip, 150, 4096, 0)),
                ("RAW 4096 sl=0", lambda: _run_raw_burst(s, ip, 150, 4096, 0)),
                ("HML 9000 sl=10", lambda: _run_hml_burst(s, ip, 80, 9000, 10)),
                ("HML 9000 sl=0", lambda: _run_hml_burst(s, ip, 80, 9000, 0)),
                ("RAW 9000 sl=0", lambda: _run_raw_burst(s, ip, 80, 9000, 0)),
                ("HML_SOAK 4096 sl=0", lambda: _run_hml_burst(s, ip, 1500, 4096, 0, timeout_s=60.0)),
                ("RAW_SOAK 4096 sl=0", lambda: _run_raw_burst(s, ip, 1500, 4096, 0, timeout_s=60.0)),
            ]:
                r = fn()
                r["label"] = label
                t0_runs.append(r)
                print(f"   {label:18s}: {r['frames_ok']}/{r['frames']} ({r['loss_pct']}% loss) rx={r['rx_kbs']} KB/s ({r['wire_mbps']} Mbps) pps={r['pps']} crc={r.get('crc_fail','-')} hwm={r['stack_hwm']}B")
            results["t0_runs"] = t0_runs

            print(f"{_bar(70)} Suite D: T1a RoCEv2 PCAP + bursts + 1,000-frame soak...")
            pcap_path = pathlib.Path("/tmp/esp32_wroom32_roce.pcap")
            results["roce_pcap"] = _run_roce_pcap(s, ip, pcap_path)
            print("   roce_pcap:", results["roce_pcap"])
            roce_runs = []
            for label, fn in [
                ("ROCE 2501 sl=0", lambda: _run_roce_burst(s, ip, 100, 2501, 1024, 0)),
                ("ROCE 4096 sl=10", lambda: _run_roce_burst(s, ip, 150, 4096, 1024, 10)),
                ("ROCE 4096 sl=0", lambda: _run_roce_burst(s, ip, 150, 4096, 1024, 0)),
                ("ROCE 9000 sl=10", lambda: _run_roce_burst(s, ip, 80, 9000, 1024, 10)),
                ("ROCE 9000 sl=0", lambda: _run_roce_burst(s, ip, 80, 9000, 1024, 0)),
                ("ROCE_SOAK 4096 sl=0", lambda: _run_roce_burst(s, ip, 1000, 4096, 1024, 0, timeout_s=60.0)),
            ]:
                r = fn()
                r["label"] = label
                roce_runs.append(r)
                print(f"   {label:19s}: {r['frames_ok']}/{r['frames']} ({r['loss_pct']}% loss) rx={r['rx_kbs']} KB/s ({r['wire_mbps']} Mbps) icrc={r['icrc_err']} bad_crc={r['bad_crc']} bad_len={r['bad_len']} hwm={r['stack_hwm']}B")
            results["roce_runs"] = roce_runs

            print(f"{_bar(92)} Suite E: Live esp_restart() reboot recovery...")
            results["reboot_recovery"] = _run_reboot_recovery(s, ip, ssid, pw)
            print("   reboot_recovery:", results["reboot_recovery"])

    out_path = pathlib.Path(args.out_json)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(results, indent=2) + "\n")
    print(f"{_bar(100)} Saved sanitized benchmark JSON -> {out_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
