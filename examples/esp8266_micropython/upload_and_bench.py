#!/usr/bin/env python3
"""Host-side uploader & real-hardware Wi-Fi benchmark harness for ESP8266EX (ESP-12F).

Supports VirtualBox NAT hole-punching: binds VM UDP port 55101, sends a trigger
datagram to <ESP_IP>:55102 with a start delay, then immediately launches the
receiver (hml_host C11, Python HmlDLPackReceiver, or raw UDP baseline) on 55101.

Wi-Fi credentials are read ONLY from environment variables ESP_WIFI_SSID and
ESP_WIFI_PASS when --connect-wifi is passed; nothing is hardcoded or logged.
"""

from __future__ import annotations

import argparse
import base64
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
DATA_PORT = 55101
ROCE_PORT = 14791
TRIGGER_PORT = 55102
MAX_FRAG = 1428


def _open_serial(port: str, baud: int) -> serial.Serial:
    s = serial.Serial(port, baud, timeout=0.1)
    s.dtr = True
    s.rts = True
    time.sleep(0.2)
    s.read(4096)
    s.write(b"\x03\r")
    time.sleep(0.35)
    s.read(4096)
    return s


def _repl_cmd(s: serial.Serial, cmd: str, wait: float = 0.6, marker: str = ">>> ") -> str:
    s.write((cmd + "\r").encode())
    deadline = time.time() + wait
    buf = bytearray()
    while time.time() < deadline:
        chunk = s.read(4096)
        if chunk:
            buf.extend(chunk)
            if marker and buf.decode(errors="ignore").endswith(marker):
                break
        else:
            time.sleep(0.02)
    return buf.decode(errors="replace")


def _connect_wifi(s: serial.Serial) -> str:
    ssid = os.environ.get("ESP_WIFI_SSID", "")
    pw = os.environ.get("ESP_WIFI_PASS", "")
    if not ssid:
        raise RuntimeError("ESP_WIFI_SSID must be set with --connect-wifi")
    _repl_cmd(s, "import network, time", wait=1.0)
    _repl_cmd(s, "sta=network.WLAN(network.STA_IF); sta.active(True)", wait=1.5)
    _repl_cmd(s, f"sta.connect({ssid!r}, {pw!r})", wait=1.5)
    print("Waiting for ESP8266 Wi-Fi association...", flush=True)
    for _ in range(30):
        out = _repl_cmd(s, "print('ST:', sta.isconnected(), sta.status(), sta.ifconfig())", wait=1.0)
        m = re.search(r"ST:\s+(True|False)\s+(\d+)\s+\('([^']+)'", out)
        if m and m.group(1) == "True":
            ip = m.group(3)
            print(f"Wi-Fi CONNECTED: ip={ip} status={m.group(2)}", flush=True)
            return ip
        time.sleep(0.7)
    raise RuntimeError("ESP8266 failed to connect to Wi-Fi within timeout")


def _get_esp_ip(s: serial.Serial) -> str:
    _repl_cmd(s, "import network", wait=0.8)
    out = _repl_cmd(
        s,
        "sta=network.WLAN(network.STA_IF); print('IP:', sta.isconnected(), sta.ifconfig()[0])",
        wait=1.0,
    )
    m = re.search(r"IP:\s+(True|False)\s+(\d+\.\d+\.\d+\.\d+)", out)
    if not m or m.group(1) != "True":
        raise RuntimeError(f"ESP8266 Wi-Fi not connected (got: {out.strip()!r})")
    return m.group(2)


def _upload_file(s: serial.Serial, local_path: pathlib.Path, remote_name: str) -> None:
    data = local_path.read_bytes()
    b64 = base64.b64encode(data).decode("ascii")
    chunk_sz = 160  # multiple of 4 so base64 decodes cleanly per line
    chunks = [b64[i : i + chunk_sz] for i in range(0, len(b64), chunk_sz)]
    _repl_cmd(s, "import ubinascii", wait=0.8)
    _repl_cmd(s, f"_f=open({remote_name!r},'wb')", wait=0.8)
    for idx, ch in enumerate(chunks, 1):
        out = _repl_cmd(s, f"_f.write(ubinascii.a2b_base64('{ch}'))", wait=0.8)
        if "Traceback" in out or "Error" in out:
            _repl_cmd(s, "_f.close()", wait=0.5)
            raise RuntimeError(f"Upload failed at chunk {idx}/{len(chunks)}: {out}")
    _repl_cmd(s, "_f.close(); del _f", wait=0.8)
    out = _repl_cmd(s, f"import os; print('SZ:', os.stat({remote_name!r})[6])", wait=1.0)
    m = re.search(r"SZ:\s+(\d+)", out)
    got = int(m.group(1)) if m else -1
    if got != len(data):
        raise RuntimeError(f"Size mismatch for {remote_name}: got {got}, expected {len(data)}")
    print(f"Uploaded {remote_name}: {got} bytes OK ({len(chunks)} chunks)", flush=True)


def _run_crc_bench(s: serial.Serial) -> list[str]:
    # Do not pop/reload hml_crc_viper, or esp.malloc() would reserve a second native buffer.
    _repl_cmd(s, "import hml_crc_viper as hc", wait=2.5)
    out = _repl_cmd(s, "hc.self_test()", wait=8.0)
    lines = [ln.strip() for ln in out.splitlines() if ln.strip().startswith("CRC_")]
    if not lines:
        raise RuntimeError(f"CRC self_test failed:\n{out}")
    for ln in lines:
        print(f"  {ln}", flush=True)
    return lines


def _start_bench_server(s: serial.Serial) -> None:
    _repl_cmd(s, "import sys; sys.modules.pop('hml_esp8266_bench', None); import hml_esp8266_bench as hb", wait=2.5)
    s.write(b"hb.run()\r")
    deadline = time.time() + 4.0
    buf = ""
    while time.time() < deadline:
        chunk = s.read(4096)
        if chunk:
            buf += chunk.decode(errors="replace")
            if "BENCH_READY" in buf:
                print("  " + [l.strip() for l in buf.splitlines() if "BENCH_READY" in l][0], flush=True)
                return
        else:
            time.sleep(0.05)
    raise RuntimeError(f"ESP bench server did not report BENCH_READY:\n{buf}")


def _read_esp_line(s: serial.Serial, prefix: str, timeout: float = 15.0) -> str:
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
            time.sleep(0.05)
    return f"{prefix}_TIMEOUT (raw={buf[-200:]!r})"


def _send_trigger(esp_ip: str, cmd: str, expect_pong: bool = False, local_port: int = DATA_PORT) -> str:
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    u.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    u.bind(("0.0.0.0", local_port))
    u.settimeout(2.5)
    u.sendto(cmd.encode(), (esp_ip, TRIGGER_PORT))
    reply = ""
    if expect_pong:
        data, _ = u.recvfrom(128)
        reply = data.decode(errors="replace")
    u.close()
    return reply


def _drain_serial(s: serial.Serial) -> None:
    while s.read(4096):
        pass


def _run_hml_host_capture(
    s: serial.Serial,
    esp_ip: str,
    trigger: str,
    expected_frames: int,
    frame_size: int,
    timeout_s: float,
    dump_path: pathlib.Path | None = None,
) -> dict:
    _drain_serial(s)
    _send_trigger(esp_ip, trigger)
    cmd = [
        str(HML_HOST),
        "--port", str(DATA_PORT),
        "--frames", str(expected_frames),
        "--max-frame", str(max(65536, frame_size * 2)),
    ]
    if dump_path is not None:
        cmd.extend(["--dump", str(dump_path)])

    t0 = time.monotonic()
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    timed_out = False
    try:
        out, err = proc.communicate(timeout=timeout_s)
    except subprocess.TimeoutExpired:
        timed_out = True
        proc.send_signal(2)  # SIGINT so hml_host prints summary/reasm stats
        try:
            out, err = proc.communicate(timeout=3.0)
        except subprocess.TimeoutExpired:
            proc.kill()
            out, err = proc.communicate()
    wall = time.monotonic() - t0
    esp_line = _read_esp_line(
        s, "SENSOR_DONE" if trigger.startswith("SENSOR:") else "HML_DONE", timeout=10.0
    )

    combined = out + "\n" + err
    m_sum = re.search(r"summary frames=(\d+) bytes=(\d+) eof=(\d+) last_hash=(0x[0-9a-fA-F]+)", combined)
    m_re = re.search(
        r"reasm frames_ok=(\d+) frames_dropped=(\d+) frags_recv=(\d+) gaps=(\d+) crc_fail=(\d+) proto_fail=(\d+)",
        combined,
    )
    res = {
        "trigger": trigger,
        "timed_out": timed_out,
        "host_wall_s": round(wall, 3),
        "frames_ok": int(m_re.group(1)) if m_re else 0,
        "frames_dropped": int(m_re.group(2)) if m_re else 0,
        "frags_recv": int(m_re.group(3)) if m_re else 0,
        "gaps": int(m_re.group(4)) if m_re else 0,
        "crc_fail": int(m_re.group(5)) if m_re else 0,
        "proto_fail": int(m_re.group(6)) if m_re else 0,
        "bytes": int(m_sum.group(2)) if m_sum else 0,
        "last_hash": m_sum.group(4) if m_sum else "0x0",
        "esp_line": esp_line,
    }
    m_ms = re.search(r"\bms=(\d+)", esp_line)
    m_kbs = re.search(r"\bgoodput_kbs=([0-9.]+)", esp_line)
    m_ret = re.search(r"\bretries=(\d+) err=(\d+) mem=(\d+)", esp_line)
    if m_ms:
        res["esp_ms"] = int(m_ms.group(1))
    if m_kbs:
        res["esp_goodput_kbs"] = float(m_kbs.group(1))
    if m_ret:
        res["esp_retries"] = int(m_ret.group(1))
        res["esp_errs"] = int(m_ret.group(2))
        res["esp_mem_free"] = int(m_ret.group(3))
    expected_frags = expected_frames * ((frame_size + MAX_FRAG - 1) // MAX_FRAG)
    res["expected_frames"] = expected_frames
    res["expected_frags"] = expected_frags
    res["loss_pct"] = round(100.0 * (expected_frames - res["frames_ok"]) / expected_frames, 2)
    return res


def _run_raw_udp_capture(
    s: serial.Serial,
    esp_ip: str,
    frames: int,
    frame_size: int,
    sleep_ms: int,
    delay_ms: int = 1500,
    idle_timeout_s: float = 2.5,
) -> dict:
    frag_cnt = (frame_size + MAX_FRAG - 1) // MAX_FRAG
    expected_dgrams = frames * frag_cnt
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    u.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    u.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024 * 1024)
    u.bind(("0.0.0.0", DATA_PORT))
    trigger = f"RAW:{frames}:{frame_size}:{sleep_ms}:{delay_ms}"
    _drain_serial(s)
    u.sendto(trigger.encode(), (esp_ip, TRIGGER_PORT))
    u.settimeout(delay_ms / 1000.0 + 4.0)

    seen_per_frame: dict[int, set[int]] = {}
    dgrams = 0
    total_bytes = 0
    t_first = None
    t_last = None
    while dgrams < expected_dgrams:
        try:
            data, _ = u.recvfrom(2048)
        except socket.timeout:
            break
        now = time.monotonic()
        if t_first is None:
            t_first = now
            u.settimeout(idle_timeout_s)
        t_last = now
        dgrams += 1
        total_bytes += len(data)
        if len(data) >= 8:
            fno, fidx = struct.unpack_from(">II", data, 0)
            seen_per_frame.setdefault(fno, set()).add(fidx)
    u.close()
    esp_line = _read_esp_line(s, "RAW_DONE", timeout=10.0)
    complete_frames = sum(1 for v in seen_per_frame.values() if len(v) == frag_cnt)
    span_s = max(0.001, (t_last - t_first)) if (t_first is not None and t_last is not None) else 0.001
    m_kbs = re.search(r"\bgoodput_kbs=([0-9.]+)", esp_line)
    m_ms = re.search(r"\bms=(\d+)", esp_line)
    return {
        "mode": "RAW",
        "frames_sent": frames,
        "frame_size": frame_size,
        "sleep_ms": sleep_ms,
        "dgrams_recv": dgrams,
        "dgrams_sent": expected_dgrams,
        "complete_frames": complete_frames,
        "loss_pct": round(100.0 * (frames - complete_frames) / frames, 2),
        "bytes_recv": total_bytes,
        "rx_span_s": round(span_s, 3),
        "rx_goodput_kbs": round((total_bytes / 1024.0) / span_s, 2),
        "esp_ms": int(m_ms.group(1)) if m_ms else 0,
        "esp_goodput_kbs": float(m_kbs.group(1)) if m_kbs else 0.0,
        "esp_line": esp_line,
    }


def _verify_sensor_dump(dump_path: pathlib.Path, frames: int) -> tuple[bool, float, float]:
    raw = dump_path.read_bytes()
    expected = frames * 1024
    if len(raw) != expected:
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


def _run_dlpack_test(s: serial.Serial, esp_ip: str, frames: int = 20) -> dict:
    _drain_serial(s)
    _send_trigger(esp_ip, f"SENSOR:{frames}:15:1500")
    env = os.environ.copy()
    env["PYTHONPATH"] = str(REPO_ROOT / "python")
    env["HML_PY_BRIDGE_LIB"] = str(PY_BRIDGE)
    cmd = [
        sys.executable, "-m", "host_mcu_lite",
        "--live", "--port", str(DATA_PORT),
        "--frames", str(frames), "--expect-bytes", "1024",
        "--timeout-ms", "15000", "--tier", "cpu",
    ]
    proc = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=20)
    esp_line = _read_esp_line(s, "SENSOR_DONE", timeout=10.0)
    pass_line = next((l.strip() for l in proc.stdout.splitlines() if "PASS:" in l or "FAIL" in l), "")
    return {"rc": proc.returncode, "summary": pass_line, "esp_line": esp_line, "stderr": proc.stderr.strip()}


def _run_roce_host_capture(
    s: serial.Serial,
    esp_ip: str,
    frames: int,
    frame_size: int,
    pmtu: int,
    sleep_ms: int,
    delay_ms: int = 1500,
    timeout_s: float = 20.0,
) -> dict:
    trigger = f"ROCE:{frames}:{frame_size}:{pmtu}:{sleep_ms}:{delay_ms}"
    _drain_serial(s)
    _send_trigger(esp_ip, trigger, local_port=ROCE_PORT)
    cmd = [
        str(HML_HOST_ROCE),
        "--port", str(ROCE_PORT),
        "--window-base", "0x100000",
        "--window-len", "65536",
        "--frame-size", str(frame_size),
        "--rkey", "0xdeadbeef",
        "--qp", "0x1234",
        "--frames", str(frames),
    ]
    t0 = time.monotonic()
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    timed_out = False
    try:
        out, err = proc.communicate(timeout=timeout_s)
    except subprocess.TimeoutExpired:
        timed_out = True
        proc.send_signal(2)
        try:
            out, err = proc.communicate(timeout=3.0)
        except subprocess.TimeoutExpired:
            proc.kill()
            out, err = proc.communicate()
    wall = time.monotonic() - t0
    esp_line = _read_esp_line(s, "ROCE_DONE", timeout=10.0)
    combined = out + "\n" + err
    m_st = re.search(
        r"stats pkts=(\d+) icrc_err=(\d+) writes=(\d+) bytes=(\d+) eof_frames=(\d+) "
        r"psn_gaps=(\d+) proto_err=(\d+) meta_drops=(\d+)",
        combined,
    )
    m_ho = re.search(r"host frames=(\d+) bytes=(\d+) bad_len=(\d+) bad_crc=(\d+)", combined)
    m_ms = re.search(r"\bms=(\d+)", esp_line)
    m_kbs = re.search(r"\bgoodput_kbs=([0-9.]+)", esp_line)
    m_ret = re.search(r"\bretries=(\d+) err=(\d+) mem=(\d+)", esp_line)
    esp_ms = int(m_ms.group(1)) if m_ms else 0
    host_bytes = int(m_ho.group(2)) if m_ho else 0
    rx_kbs = (host_bytes / 1024.0) / max(0.001, esp_ms / 1000.0) if esp_ms else 0.0
    frames_ok = int(m_ho.group(1)) if m_ho else 0
    return {
        "trigger": trigger,
        "rc": proc.returncode,
        "timed_out": timed_out,
        "host_wall_s": round(wall, 3),
        "frames_ok": frames_ok,
        "expected_frames": frames,
        "loss_pct": round(100.0 * (frames - frames_ok) / frames, 2),
        "pkts": int(m_st.group(1)) if m_st else 0,
        "icrc_err": int(m_st.group(2)) if m_st else -1,
        "writes": int(m_st.group(3)) if m_st else 0,
        "eof_frames": int(m_st.group(5)) if m_st else 0,
        "psn_gaps": int(m_st.group(6)) if m_st else -1,
        "proto_err": int(m_st.group(7)) if m_st else -1,
        "meta_drops": int(m_st.group(8)) if m_st else -1,
        "bad_len": int(m_ho.group(3)) if m_ho else -1,
        "bad_crc": int(m_ho.group(4)) if m_ho else -1,
        "host_bytes": host_bytes,
        "esp_ms": esp_ms,
        "tx_kbs": float(m_kbs.group(1)) if m_kbs else 0.0,
        "rx_kbs": round(rx_kbs, 2),
        "retries": int(m_ret.group(1)) if m_ret else 0,
        "errs": int(m_ret.group(2)) if m_ret else 0,
        "mem": int(m_ret.group(3)) if m_ret else 0,
        "esp_line": esp_line,
    }


def _run_roce_pcap_verify(
    s: serial.Serial,
    esp_ip: str,
    frames: int = 2,
    frame_size: int = 2501,
    pmtu: int = 1024,
    pcap_path: pathlib.Path = pathlib.Path("/tmp/esp8266_roce_live.pcap"),
) -> dict:
    expected_pkts = frames * ((frame_size + pmtu - 1) // pmtu + 1)
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    u.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    u.bind(("0.0.0.0", ROCE_PORT))
    trigger = f"ROCE:{frames}:{frame_size}:{pmtu}:20:1500"
    _drain_serial(s)
    u.sendto(trigger.encode(), (esp_ip, TRIGGER_PORT))
    u.settimeout(5.0)

    raw_pkts: list[bytes] = []
    while len(raw_pkts) < expected_pkts:
        try:
            data, _ = u.recvfrom(2048)
        except socket.timeout:
            break
        raw_pkts.append(data)
        u.settimeout(2.0)
    u.close()
    esp_line = _read_esp_line(s, "ROCE_DONE", timeout=10.0)

    eth_hdr = b"\x00\x11\x22\x33\x44\x55\xa4\xcf\x12\xdd\x55\x42\x08\x00"
    now = time.time()
    verified = 0
    lines = []
    with pcap_path.open("wb") as f:
        f.write(struct.pack("<IHHiIII", 0xA1B2C3D4, 2, 4, 0, 0, 65535, 1))
        for idx, ip in enumerate(raw_pkts):
            frame = eth_hdr + ip
            sec = int(now)
            usec = int((now - sec) * 1e6) + idx
            f.write(struct.pack("<IIII", sec, usec, len(frame), len(frame)))
            f.write(frame)
            ihl = (ip[0] & 0x0F) * 4
            bth = ip[ihl + 8 : ihl + 20]
            op, pad = bth[0], (bth[1] >> 4) & 3
            pkey = struct.unpack("!H", bth[2:4])[0]
            dqp = (bth[5] << 16) | (bth[6] << 8) | bth[7]
            psn = (bth[9] << 16) | (bth[10] << 8) | bth[11]
            va, rkey, dmalen = struct.unpack("!QII", ip[ihl + 20 : ihl + 36])
            has_imm = op in (0x2B, 0x0B)
            imm = struct.unpack("!I", ip[ihl + 36 : ihl + 40])[0] if has_imm else None
            pay_off = ihl + (40 if has_imm else 36)
            wire_pay = len(ip) - pay_off - 4
            masked = bytearray(b"\xff" * 8) + bytearray(ip[:-4])
            masked[8 + 1] = 0xFF
            masked[8 + 8] = 0xFF
            masked[8 + 10] = 0xFF
            masked[8 + 11] = 0xFF
            masked[8 + ihl + 6] = 0xFF
            masked[8 + ihl + 7] = 0xFF
            masked[8 + ihl + 8 + 4] = 0xFF
            calc_icrc = zlib.crc32(bytes(masked)) & 0xFFFFFFFF
            wire_icrc = struct.unpack("<I", ip[-4:])[0]
            ok = (
                pkey == 0xFFFF
                and dqp == 0x001234
                and rkey == 0xDEADBEEF
                and wire_pay % 4 == 0
                and wire_pay - pad == dmalen
                and calc_icrc == wire_icrc
            )
            if ok:
                verified += 1
            op_name = {0x2A: "UC_WRITE_ONLY", 0x2B: "UC_WRITE_IMM"}.get(op, hex(op))
            imm_s = f"0x{imm:08x}" if imm is not None else "    -     "
            lines.append(
                f"PKT[{idx}] {op_name:13s} PKey=0x{pkey:04x} QP=0x{dqp:06x} PSN=0x{psn:06x} "
                f"VA=0x{va:06x} DMALen={dmalen:4d} Pad={pad} Imm={imm_s} ICRC=0x{wire_icrc:08x} "
                f"[{'OK' if ok else 'FAIL'}]"
            )
    return {
        "pcap": str(pcap_path),
        "pkts": len(raw_pkts),
        "expected_pkts": expected_pkts,
        "verified": verified,
        "lines": lines,
        "esp_line": esp_line,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="ESP8266 MicroPython+Viper HML UDP benchmark harness")
    ap.add_argument("--port", default="/dev/ttyUSB0")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--connect-wifi", action="store_true")
    ap.add_argument("--upload-only", action="store_true")
    ap.add_argument("--no-upload", action="store_true")
    ap.add_argument("--bench", action="store_true")
    ap.add_argument("--roce", action="store_true")
    ap.add_argument("--soak-seconds", type=int, default=65)
    ap.add_argument("--soak-only", action="store_true")
    ap.add_argument("--soak-size", type=int, default=4096)
    ap.add_argument("--soak-sleep", type=int, default=15)
    ap.add_argument("--soak-frames", type=int, default=0)
    ap.add_argument("--esp-ip", default="")
    args = ap.parse_args()

    s = _open_serial(args.port, args.baud)
    try:
        if args.connect_wifi:
            esp_ip = _connect_wifi(s)
        else:
            esp_ip = args.esp_ip or _get_esp_ip(s)
        print(f"ESP8266 IP: {esp_ip}", flush=True)

        if not args.no_upload:
            _upload_file(s, SCRIPT_DIR / "hml_crc_viper.py", "hml_crc_viper.py")
            _upload_file(s, SCRIPT_DIR / "hml_esp8266_bench.py", "hml_esp8266_bench.py")

        if args.upload_only:
            return 0

        print("\n[1/6] ESP8266 CRC-16/CCITT benchmark (pure Python vs Viper)...", flush=True)
        _run_crc_bench(s)

        print("\n[2/6] Starting ESP8266 UDP benchmark server + hole-punch PING...", flush=True)
        _start_bench_server(s)
        pong = _send_trigger(esp_ip, "PING", expect_pong=True)
        print(f"  PING -> {pong}", flush=True)

        if not args.bench and not args.soak_only and not args.roce:
            return 0

        if args.roce:
            print("\n[ROCE 1/3] ESP8266EX T1a RoCEv2 E2E -> C11 hml_host_roce (20 x 2501 B, PMTU=1024, PadCnt=3, ImmDt=0x2B)...", flush=True)
            r1 = _run_roce_host_capture(s, esp_ip, 20, 2501, 1024, 20, timeout_s=25.0)
            print(f"  {r1}", flush=True)
            time.sleep(0.5)

            print("\n[ROCE 2/3] ESP8266EX T1a RoCEv2 4096 B sweep (PMTU=1024, sleep=20ms & 0ms)...", flush=True)
            for sl in (20, 0):
                rr = _run_roce_host_capture(s, esp_ip, 25, 4096, 1024, sl, timeout_s=25.0)
                print(
                    f"  sleep={sl:2d}ms ok={rr['frames_ok']}/{rr['expected_frames']} loss={rr['loss_pct']:.2f}% "
                    f"pkts={rr['pkts']} icrc_err={rr['icrc_err']} proto_err={rr['proto_err']} "
                    f"psn_gaps={rr['psn_gaps']} bad_len={rr['bad_len']} bad_crc={rr['bad_crc']} "
                    f"esp_ms={rr['esp_ms']} tx_kbs={rr['tx_kbs']:.1f} rx_kbs={rr['rx_kbs']:.1f} "
                    f"retries={rr['retries']} errs={rr['errs']} mem={rr['mem']}",
                    flush=True,
                )
                time.sleep(0.5)

            print("\n[ROCE 3/3] Live ESP8266EX RoCEv2 Wireshark PCAP capture + independent Annex A17 zlib ICRC verify...", flush=True)
            rp = _run_roce_pcap_verify(s, esp_ip, 2, 2501, 1024)
            for ln in rp["lines"]:
                print(f"  {ln}", flush=True)
            print(f"  PCAP={rp['pcap']} verified={rp['verified']}/{rp['expected_pkts']} {rp['esp_line']}", flush=True)
            return 0 if (r1["icrc_err"] == 0 and r1["proto_err"] == 0 and rp["verified"] == rp["expected_pkts"]) else 1

        if args.soak_only:
            sz = args.soak_size
            sl = args.soak_sleep
            # Calibrate frame rate with a short 20-frame probe if --soak-frames is 0.
            if args.soak_frames > 0:
                soak_frames = args.soak_frames
                est_wall = max(args.soak_seconds, 65) + 15.0
            else:
                rp = _run_hml_host_capture(s, esp_ip, f"HML:20:{sz}:{sl}:1500", 20, sz, 20.0)
                ms_pf = max(5.0, rp.get("esp_ms", 500) / 20.0)
                soak_frames = max(100, int((args.soak_seconds * 1000.0) / ms_pf) + 1)
                est_wall = soak_frames * ms_pf / 1000.0
                print(
                    f"  CALIBRATE: {sz}B sleep={sl}ms -> {ms_pf:.2f} ms/frame "
                    f"({rp.get('esp_goodput_kbs', 0):.1f} KB/s, ok={rp['frames_ok']}/20)",
                    flush=True,
                )
            print(
                f"\n[SOAK] HML {sz} B x {soak_frames} frames (sleep={sl} ms, est ~{est_wall:.1f}s)...",
                flush=True,
            )
            r_soak = _run_hml_host_capture(
                s, esp_ip, f"HML:{soak_frames}:{sz}:{sl}:1500", soak_frames, sz, est_wall + 25.0
            )
            esp_s = max(0.001, r_soak.get("esp_ms", 1) / 1000.0)
            rx_kbs = (r_soak["bytes"] / 1024.0) / esp_s
            exact_wire_bytes = r_soak["bytes"] + r_soak["frags_recv"] * (28 + 2 + 20 + 8)
            wire_mbps = (exact_wire_bytes * 8.0) / esp_s / 1e6
            payload_mbps = (r_soak["bytes"] * 8.0) / esp_s / 1e6
            print(
                f"  SOAK_RESULT: ok={r_soak['frames_ok']}/{soak_frames} loss={r_soak['loss_pct']:.2f}% "
                f"frags={r_soak['frags_recv']}/{r_soak['expected_frags']} "
                f"gaps={r_soak['gaps']} drops={r_soak['frames_dropped']} "
                f"crc_fail={r_soak['crc_fail']} proto_fail={r_soak['proto_fail']} "
                f"esp_s={esp_s:.2f}s host_s={r_soak['host_wall_s']:.2f}s "
                f"tx_kbs={r_soak.get('esp_goodput_kbs', 0):.2f} rx_kbs={rx_kbs:.2f} "
                f"payload_mbps={payload_mbps:.3f} wire_est_mbps={wire_mbps:.3f} "
                f"retries={r_soak.get('esp_retries', 0)} errs={r_soak.get('esp_errs', 0)} "
                f"mem={r_soak.get('esp_mem_free', 0)}",
                flush=True,
            )
            return 0

        print("\n[3/6] Functional sensor E2E -> C11 hml_host (20 x 1024 B)...", flush=True)
        with tempfile.TemporaryDirectory() as td:
            dump = pathlib.Path(td) / "sensor.bin"
            r_sens = _run_hml_host_capture(s, esp_ip, "SENSOR:20:15:1500", 20, 1024, 12.0, dump)
            ok_wf, max_err, peak = _verify_sensor_dump(dump, 20)
            print(f"  {r_sens}", flush=True)
            print(f"  waveform_ok={ok_wf} max_abs_err={max_err:.6f} anom_peak={peak:.3f}", flush=True)

        print("\n[4/6] Live physical ESP8266 -> Python HmlDLPackReceiver --live (20 x 1024 B)...", flush=True)
        r_dl = _run_dlpack_test(s, esp_ip, 20)
        print(f"  rc={r_dl['rc']} {r_dl['summary']}", flush=True)
        print(f"  {r_dl['esp_line']}", flush=True)

        print("\n[5/6] Multi-fragment HML v1 throughput sweep & raw UDP baseline...", flush=True)
        best_stable_4k = None
        for sz, sleeps, nframes in (
            (4096, (25, 15, 10, 5, 2, 0), 40),
            (9000, (40, 20, 10, 0), 25),
        ):
            print(f"  --- HML v1 {sz} B ({(sz + MAX_FRAG - 1) // MAX_FRAG} frags/frame) ---", flush=True)
            for sl in sleeps:
                est_s = nframes * max(0.03, sl / 1000.0 + (sz / 1428.0) * 0.012) + 6.0
                r = _run_hml_host_capture(
                    s, esp_ip, f"HML:{nframes}:{sz}:{sl}:1500", nframes, sz, max(12.0, est_s)
                )
                rx_kbs = (r["bytes"] / 1024.0) / max(0.001, (r.get("esp_ms", 1) / 1000.0))
                print(
                    f"    sleep={sl:2d}ms ok={r['frames_ok']:2d}/{nframes} loss={r['loss_pct']:5.2f}% "
                    f"frags={r['frags_recv']}/{r['expected_frags']} gaps={r['gaps']} crc_fail={r['crc_fail']} "
                    f"proto_fail={r['proto_fail']} esp_ms={r.get('esp_ms',0)} "
                    f"tx_kbs={r.get('esp_goodput_kbs',0):.1f} rx_kbs={rx_kbs:.1f} "
                    f"retries={r.get('esp_retries',0)} mem={r.get('esp_mem_free',0)}",
                    flush=True,
                )
                if sz == 4096 and r["frames_ok"] == nframes and r["gaps"] == 0 and r["crc_fail"] == 0:
                    best_stable_4k = (sl, r.get("esp_ms", 1000) / nframes)
                time.sleep(0.6)

            # Raw UDP comparison: ceiling (sleep=0) + matched paced
            for sl in (sleeps[1], 0):
                rr = _run_raw_udp_capture(s, esp_ip, nframes, sz, sl)
                print(
                    f"    [RAW] sleep={sl:2d}ms complete={rr['complete_frames']:2d}/{nframes} "
                    f"dgrams={rr['dgrams_recv']}/{rr['dgrams_sent']} loss={rr['loss_pct']:5.2f}% "
                    f"esp_ms={rr['esp_ms']} tx_kbs={rr['esp_goodput_kbs']:.1f} rx_kbs={rr['rx_goodput_kbs']:.1f}",
                    flush=True,
                )
                time.sleep(0.6)

        # Also compare 1024 B raw UDP ceiling
        rr1k = _run_raw_udp_capture(s, esp_ip, 60, 1024, 0)
        print(
            f"  [RAW] 1024B sleep=0ms complete={rr1k['complete_frames']}/60 "
            f"dgrams={rr1k['dgrams_recv']}/{rr1k['dgrams_sent']} loss={rr1k['loss_pct']:5.2f}% "
            f"esp_ms={rr1k['esp_ms']} tx_kbs={rr1k['esp_goodput_kbs']:.1f} rx_kbs={rr1k['rx_goodput_kbs']:.1f}",
            flush=True,
        )
        rh1k = _run_hml_host_capture(s, esp_ip, "HML:60:1024:0:1500", 60, 1024, 15.0)
        rx1k = (rh1k["bytes"] / 1024.0) / max(0.001, (rh1k.get("esp_ms", 1) / 1000.0))
        print(
            f"  [HML] 1024B sleep=0ms ok={rh1k['frames_ok']}/60 loss={rh1k['loss_pct']:5.2f}% "
            f"frags={rh1k['frags_recv']}/{rh1k['expected_frags']} gaps={rh1k['gaps']} crc_fail={rh1k['crc_fail']} "
            f"esp_ms={rh1k.get('esp_ms',0)} tx_kbs={rh1k.get('esp_goodput_kbs',0):.1f} rx_kbs={rx1k:.1f}",
            flush=True,
        )

        # [6/6] >=60-second sustained 0%-loss soak at safest 4096 B rate
        if args.soak_seconds > 0:
            sl_soak, ms_per_frame = best_stable_4k if best_stable_4k else (25, 80.0)
            # Add a slight pacing margin if we picked a tight sleep_ms
            if sl_soak == 0:
                sl_soak = 5
                ms_per_frame += 5.0
            soak_frames = max(100, int((args.soak_seconds * 1000.0) / max(20.0, ms_per_frame)))
            est_wall = soak_frames * ms_per_frame / 1000.0
            print(
                f"\n[6/6] Sustained {args.soak_seconds}s+ soak: HML 4096 B x {soak_frames} frames "
                f"(sleep={sl_soak} ms, est ~{est_wall:.1f}s)...",
                flush=True,
            )
            r_soak = _run_hml_host_capture(
                s, esp_ip, f"HML:{soak_frames}:4096:{sl_soak}:1500", soak_frames, 4096, est_wall + 25.0
            )
            esp_s = max(0.001, r_soak.get("esp_ms", 1) / 1000.0)
            rx_kbs = (r_soak["bytes"] / 1024.0) / esp_s
            # Exact wire bytes per received fragment: payload + 28B HML hdr + 2B payload CRC + 20B IPv4 + 8B UDP.
            exact_wire_bytes = r_soak["bytes"] + r_soak["frags_recv"] * (28 + 2 + 20 + 8)
            wire_mbps = (exact_wire_bytes * 8.0) / esp_s / 1e6
            payload_mbps = (r_soak["bytes"] * 8.0) / esp_s / 1e6
            print(
                f"  SOAK_RESULT: ok={r_soak['frames_ok']}/{soak_frames} loss={r_soak['loss_pct']:.2f}% "
                f"gaps={r_soak['gaps']} drops={r_soak['frames_dropped']} "
                f"crc_fail={r_soak['crc_fail']} proto_fail={r_soak['proto_fail']} "
                f"esp_s={esp_s:.2f}s rx_kbs={rx_kbs:.2f} payload_mbps={payload_mbps:.3f} "
                f"wire_est_mbps={wire_mbps:.3f} retries={r_soak.get('esp_retries',0)} "
                f"mem={r_soak.get('esp_mem_free',0)}",
                flush=True,
            )
        return 0
    finally:
        s.close()


if __name__ == "__main__":
    raise SystemExit(main())
