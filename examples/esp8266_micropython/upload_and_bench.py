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


def _bar(pct: int, width: int = 20) -> str:
    pct = max(0, min(100, pct))
    filled = int(width * pct / 100)
    return "[" + ("#" * filled) + ("." * (width - filled)) + f"] {pct:3d}%"


def _run_with_rusage(cmd: list[str], timeout_s: float) -> tuple[int, str, str, bool, float, int]:
    """Run subprocess and collect exact CPU time (s) & peak RSS (KB) via os.wait4."""
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    out_buf: list[str] = []
    err_buf: list[str] = []

    def _drain(pipe, dest):
        try:
            dest.append(pipe.read())
        finally:
            pipe.close()

    t_out = threading.Thread(target=_drain, args=(proc.stdout, out_buf), daemon=True)
    t_err = threading.Thread(target=_drain, args=(proc.stderr, err_buf), daemon=True)
    t_out.start()
    t_err.start()

    timed_out = False
    deadline = time.monotonic() + timeout_s
    sig_sent = False
    kill_at = 0.0
    status = 0
    rusage = None
    while True:
        pid, st, ru = os.wait4(proc.pid, os.WNOHANG)
        if pid != 0:
            status = st
            rusage = ru
            break
        now = time.monotonic()
        if not sig_sent and now >= deadline:
            timed_out = True
            sig_sent = True
            kill_at = now + 3.0
            try:
                proc.send_signal(2)  # SIGINT so hml_host / hml_host_roce prints stats
            except ProcessLookupError:
                pass
        elif sig_sent and now >= kill_at:
            try:
                proc.kill()
            except ProcessLookupError:
                pass
            _, status, rusage = os.wait4(proc.pid, 0)
            break
        time.sleep(0.05)

    t_out.join(timeout=3.0)
    t_err.join(timeout=3.0)
    rc = os.waitstatus_to_exitcode(status)
    cpu_s = (rusage.ru_utime + rusage.ru_stime) if rusage else 0.0
    rss_kb = int(rusage.ru_maxrss) if rusage else 0
    return rc, "".join(out_buf), "".join(err_buf), timed_out, cpu_s, rss_kb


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
    rc, out, err, timed_out, cpu_s, rss_kb = _run_with_rusage(cmd, timeout_s)
    wall = time.monotonic() - t0
    esp_line = _read_esp_line(
        s, "SENSOR_DONE" if trigger.startswith("SENSOR:") else "HML_DONE", timeout=15.0
    )

    combined = out + "\n" + err
    m_sum = re.search(r"summary frames=(\d+) bytes=(\d+) eof=(\d+) last_hash=(0x[0-9a-fA-F]+)", combined)
    m_re = re.search(
        r"reasm frames_ok=(\d+) frames_dropped=(\d+) frags_recv=(\d+) gaps=(\d+) crc_fail=(\d+) proto_fail=(\d+)",
        combined,
    )
    res = {
        "trigger": trigger,
        "rc": rc,
        "timed_out": timed_out,
        "host_wall_s": round(wall, 3),
        "host_cpu_s": round(cpu_s, 3),
        "host_rss_kb": rss_kb,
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
    m_ret = re.search(r"\bretries=(\d+) err=(\d+)(?:\s+esp_free=(\d+))?\s+mem=(\d+)", esp_line)
    if m_ms:
        res["esp_ms"] = int(m_ms.group(1))
    if m_kbs:
        res["esp_goodput_kbs"] = float(m_kbs.group(1))
    if m_ret:
        res["esp_retries"] = int(m_ret.group(1))
        res["esp_errs"] = int(m_ret.group(2))
        res["esp_free"] = int(m_ret.group(3)) if m_ret.group(3) else 0
        res["esp_mem_free"] = int(m_ret.group(4))
    esp_s = max(0.001, res.get("esp_ms", 1) / 1000.0)
    res["rx_kbs"] = round((res["bytes"] / 1024.0) / esp_s, 2)
    res["pps"] = round(res["frags_recv"] / esp_s, 1)
    exact_wire_bytes = res["bytes"] + res["frags_recv"] * (28 + 2 + 20 + 8)
    res["wire_mbps"] = round((exact_wire_bytes * 8.0) / esp_s / 1e6, 3)
    res["payload_mbps"] = round((res["bytes"] * 8.0) / esp_s / 1e6, 3)
    res["host_cpu_pct"] = round(100.0 * cpu_s / esp_s, 2)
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
    frag_sleep_ms: int = 0,
) -> dict:
    frag_cnt = (frame_size + MAX_FRAG - 1) // MAX_FRAG
    expected_dgrams = frames * frag_cnt
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    u.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    u.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024 * 1024)
    u.bind(("0.0.0.0", DATA_PORT))
    trigger = f"RAW:{frames}:{frame_size}:{sleep_ms}:{delay_ms}:{frag_sleep_ms}"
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
    esp_line = _read_esp_line(s, "RAW_DONE", timeout=15.0)
    complete_frames = sum(1 for v in seen_per_frame.values() if len(v) == frag_cnt)
    span_s = max(0.001, (t_last - t_first)) if (t_first is not None and t_last is not None) else 0.001
    m_kbs = re.search(r"\bgoodput_kbs=([0-9.]+)", esp_line)
    m_ms = re.search(r"\bms=(\d+)", esp_line)
    m_ret = re.search(r"\bretries=(\d+) err=(\d+)(?:\s+esp_free=(\d+))?\s+mem=(\d+)", esp_line)
    esp_ms = int(m_ms.group(1)) if m_ms else 0
    esp_s = max(0.001, esp_ms / 1000.0) if esp_ms else span_s
    return {
        "mode": "RAW",
        "frames_sent": frames,
        "frame_size": frame_size,
        "sleep_ms": sleep_ms,
        "frag_sleep_ms": frag_sleep_ms,
        "dgrams_recv": dgrams,
        "dgrams_sent": expected_dgrams,
        "complete_frames": complete_frames,
        "loss_pct": round(100.0 * (frames - complete_frames) / frames, 2),
        "bytes_recv": total_bytes,
        "rx_span_s": round(span_s, 3),
        "rx_goodput_kbs": round((total_bytes / 1024.0) / span_s, 2),
        "pps": round(dgrams / esp_s, 1),
        "wire_mbps": round(((total_bytes + dgrams * 28) * 8.0) / esp_s / 1e6, 3),
        "esp_ms": esp_ms,
        "esp_goodput_kbs": float(m_kbs.group(1)) if m_kbs else 0.0,
        "retries": int(m_ret.group(1)) if m_ret else 0,
        "errs": int(m_ret.group(2)) if m_ret else 0,
        "esp_free": int(m_ret.group(3)) if (m_ret and m_ret.group(3)) else 0,
        "esp_mem": int(m_ret.group(4)) if m_ret else 0,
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
    frag_sleep_ms: int = 0,
) -> dict:
    trigger = f"ROCE:{frames}:{frame_size}:{pmtu}:{sleep_ms}:{delay_ms}:{frag_sleep_ms}"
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
    rc, out, err, timed_out, cpu_s, rss_kb = _run_with_rusage(cmd, timeout_s)
    wall = time.monotonic() - t0
    esp_line = _read_esp_line(s, "ROCE_DONE", timeout=15.0)
    combined = out + "\n" + err
    m_st = re.search(
        r"stats pkts=(\d+) icrc_err=(\d+) writes=(\d+) bytes=(\d+) eof_frames=(\d+) "
        r"psn_gaps=(\d+) proto_err=(\d+) meta_drops=(\d+)",
        combined,
    )
    m_ho = re.search(r"host frames=(\d+) bytes=(\d+) bad_len=(\d+) bad_crc=(\d+)", combined)
    m_ms = re.search(r"\bms=(\d+)", esp_line)
    m_kbs = re.search(r"\bgoodput_kbs=([0-9.]+)", esp_line)
    m_ret = re.search(r"\bretries=(\d+) err=(\d+)(?:\s+esp_free=(\d+))?\s+mem=(\d+)", esp_line)
    esp_ms = int(m_ms.group(1)) if m_ms else 0
    esp_s = max(0.001, esp_ms / 1000.0)
    pkts = int(m_st.group(1)) if m_st else 0
    host_bytes = int(m_ho.group(2)) if m_ho else 0
    rx_kbs = (host_bytes / 1024.0) / esp_s if esp_ms else 0.0
    # Outer UDP wire bytes per RoCEv2 packet: IPv4(20)+UDP(8)+BTH(12)+RETH(16)+ICRC(4)=60B (+4B ImmDt on EOF meta) + outer IPv4/UDP(28B)
    est_wire_bytes = host_bytes + pkts * (60 + 28)
    frames_ok = int(m_ho.group(1)) if m_ho else 0
    return {
        "trigger": trigger,
        "rc": rc,
        "timed_out": timed_out,
        "host_wall_s": round(wall, 3),
        "host_cpu_s": round(cpu_s, 3),
        "host_cpu_pct": round(100.0 * cpu_s / esp_s, 2) if esp_ms else 0.0,
        "host_rss_kb": rss_kb,
        "frames_ok": frames_ok,
        "expected_frames": frames,
        "expected_pkts": frames * ((frame_size + pmtu - 1) // pmtu + 1),
        "loss_pct": round(100.0 * (frames - frames_ok) / frames, 2),
        "pkts": pkts,
        "pps": round(pkts / esp_s, 1) if esp_ms else 0.0,
        "payload_mbps": round((host_bytes * 8.0) / esp_s / 1e6, 3) if esp_ms else 0.0,
        "wire_mbps": round((est_wire_bytes * 8.0) / esp_s / 1e6, 3) if esp_ms else 0.0,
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
        "esp_free": int(m_ret.group(3)) if (m_ret and m_ret.group(3)) else 0,
        "mem": int(m_ret.group(4)) if m_ret else 0,
        "esp_line": esp_line,
    }


def _run_reboot_recovery_test(s: serial.Serial, esp_ip: str) -> dict:
    """Stream 20 frames, hard-reset ESP8266 via machine.reset(), stream 20 more from seq=0."""
    cmd = [str(HML_HOST), "--port", str(DATA_PORT), "--frames", "40", "--max-frame", "65536"]
    _drain_serial(s)
    _send_trigger(esp_ip, "HML:20:1024:10:1500:0")
    t0 = time.monotonic()
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)

    nat_ip, nat_port = "", 0
    dest_line = _read_esp_line(s, "DEST ", timeout=5.0)
    m_d = re.search(r"DEST (\S+) (\d+)", dest_line)
    if m_d:
        nat_ip, nat_port = m_d.group(1), int(m_d.group(2))
    done1 = _read_esp_line(s, "HML_DONE", timeout=10.0)

    # Hard-reset ESP8266 mid-stream while hml_host stays running on port 55101.
    s.write(b"\x03\r")
    time.sleep(0.25)
    s.read(4096)
    s.write(b"import machine; machine.reset()\r")
    time.sleep(2.5)
    s.read(4096)
    reconnected = False
    for _ in range(15):
        out = _repl_cmd(
            s, "import network; sta=network.WLAN(network.STA_IF); print('W:', sta.isconnected(), sta.ifconfig()[0])",
            wait=0.8,
        )
        if "W: True" in out:
            reconnected = True
            break
    done2 = "SKIPPED"
    if reconnected and nat_ip and nat_port:
        _repl_cmd(s, "import machine; machine.freq(160000000)", wait=0.6)
        _repl_cmd(s, "import hml_esp8266_bench as hb", wait=2.5)
        s.write(f"hb.send_hml_direct({nat_ip!r}, {nat_port}, 20, 1024, 10, 0)\r".encode())
        done2 = _read_esp_line(s, "HML_DONE", timeout=12.0)

    timed_out = False
    try:
        out, err = proc.communicate(timeout=8.0)
    except subprocess.TimeoutExpired:
        timed_out = True
        proc.send_signal(2)
        out, err = proc.communicate(timeout=3.0)
    wall = time.monotonic() - t0
    combined = out + "\n" + err
    m_re = re.search(
        r"reasm frames_ok=(\d+) frames_dropped=(\d+) frags_recv=(\d+) gaps=(\d+) crc_fail=(\d+) proto_fail=(\d+)",
        combined,
    )
    return {
        "nat": f"{nat_ip}:{nat_port}",
        "reconnected": reconnected,
        "timed_out": timed_out,
        "wall_s": round(wall, 2),
        "frames_ok": int(m_re.group(1)) if m_re else 0,
        "frames_dropped": int(m_re.group(2)) if m_re else 0,
        "frags_recv": int(m_re.group(3)) if m_re else 0,
        "gaps": int(m_re.group(4)) if m_re else 0,
        "crc_fail": int(m_re.group(5)) if m_re else 0,
        "proto_fail": int(m_re.group(6)) if m_re else 0,
        "done1": done1,
        "done2": done2,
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


def _run_receiver_live(
    cmd: list[str],
    idle_s: float = 3.0,
    max_s: float = 150.0,
    start_grace_s: float = 6.0,
) -> tuple[int, str, str, float, float, int]:
    """Run hml_host / hml_host_roce --verbose with per-frame timing & idle SIGINT."""
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, bufsize=1)
    out_lines: list[str] = []
    err_buf: list[str] = []
    state = {"t_first": None, "t_last": None}
    lock = threading.Lock()

    def _drain_out():
        try:
            for ln in proc.stdout:
                if ln.startswith("frame "):
                    now = time.monotonic()
                    with lock:
                        if state["t_first"] is None:
                            state["t_first"] = now
                        state["t_last"] = now
                out_lines.append(ln)
        finally:
            proc.stdout.close()

    def _drain_err():
        try:
            err_buf.append(proc.stderr.read())
        finally:
            proc.stderr.close()

    t_out = threading.Thread(target=_drain_out, daemon=True)
    t_err = threading.Thread(target=_drain_err, daemon=True)
    t_out.start()
    t_err.start()

    t_start = time.monotonic()
    sig_sent = False
    kill_at = 0.0
    status = 0
    rusage = None
    while True:
        pid, st, ru = os.wait4(proc.pid, os.WNOHANG)
        if pid != 0:
            status = st
            rusage = ru
            break
        now = time.monotonic()
        with lock:
            t_last = state["t_last"]
        if not sig_sent:
            should_stop = (now - t_start >= max_s) or (
                t_last is not None and (now - t_last >= idle_s)
            ) or (t_last is None and (now - t_start >= start_grace_s))
            if should_stop:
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
            _, status, rusage = os.wait4(proc.pid, 0)
            break
        time.sleep(0.05)

    t_out.join(timeout=3.0)
    t_err.join(timeout=3.0)
    rc = os.waitstatus_to_exitcode(status)
    cpu_s = (rusage.ru_utime + rusage.ru_stime) if rusage else 0.0
    rss_kb = int(rusage.ru_maxrss) if rusage else 0
    with lock:
        tf, tl = state["t_first"], state["t_last"]
    span_s = max(0.001, (tl - tf)) if (tf is not None and tl is not None and tl > tf) else 0.001
    return rc, "".join(out_lines), "".join(err_buf), span_s, cpu_s, rss_kb


def _wifi_hml_run(esp_ip: str, frames: int, frame_size: int, sleep_ms: int, delay_ms: int = 1500, max_s: float = 150.0) -> dict:
    trigger = f"HML:{frames}:{frame_size}:{sleep_ms}:{delay_ms}"
    _send_trigger(esp_ip, trigger)
    cmd = [
        str(HML_HOST), "--port", str(DATA_PORT),
        "--frames", str(frames), "--max-frame", str(max(65536, frame_size * 2)), "--verbose",
    ]
    _, out, err, span_s, cpu_s, rss_kb = _run_receiver_live(cmd, idle_s=3.0, max_s=max_s, start_grace_s=6.0)
    combined = out + "\n" + err
    m_sum = re.search(r"summary frames=(\d+) bytes=(\d+) eof=(\d+) last_hash=(0x[0-9a-fA-F]+)", combined)
    m_re = re.search(
        r"reasm frames_ok=(\d+) frames_dropped=(\d+) frags_recv=(\d+) gaps=(\d+) crc_fail=(\d+) proto_fail=(\d+)",
        combined,
    )
    ok = int(m_re.group(1)) if m_re else 0
    nbytes = int(m_sum.group(2)) if m_sum else 0
    frags = int(m_re.group(3)) if m_re else 0
    expected_frags = frames * ((frame_size + MAX_FRAG - 1) // MAX_FRAG)
    wire_bytes = nbytes + frags * (28 + 2 + 20 + 8)
    return {
        "frames_ok": ok, "expected_frames": frames,
        "loss_pct": round(100.0 * (frames - ok) / frames, 2),
        "frags": frags, "expected_frags": expected_frags,
        "drops": int(m_re.group(2)) if m_re else 0,
        "gaps": int(m_re.group(4)) if m_re else 0,
        "crc_fail": int(m_re.group(5)) if m_re else 0,
        "proto_fail": int(m_re.group(6)) if m_re else 0,
        "bytes": nbytes, "span_s": round(span_s, 2),
        "rx_kbs": round((nbytes / 1024.0) / span_s, 2),
        "pps": round(frags / span_s, 1),
        "payload_mbps": round((nbytes * 8.0) / span_s / 1e6, 3),
        "wire_mbps": round((wire_bytes * 8.0) / span_s / 1e6, 3),
        "cpu_pct": round(100.0 * cpu_s / span_s, 2),
        "rss_kb": rss_kb,
    }


def _wifi_raw_run(esp_ip: str, frames: int, frame_size: int, sleep_ms: int, delay_ms: int = 1500, idle_s: float = 2.5) -> dict:
    frag_cnt = (frame_size + MAX_FRAG - 1) // MAX_FRAG
    expected_dgrams = frames * frag_cnt
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    u.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    u.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024 * 1024)
    u.bind(("0.0.0.0", DATA_PORT))
    u.sendto(f"RAW:{frames}:{frame_size}:{sleep_ms}:{delay_ms}".encode(), (esp_ip, TRIGGER_PORT))
    u.settimeout(delay_ms / 1000.0 + 4.0)

    seen: dict[int, set[int]] = {}
    dgrams = 0
    nbytes = 0
    tf = None
    tl = None
    while dgrams < expected_dgrams:
        try:
            data, _ = u.recvfrom(2048)
        except socket.timeout:
            break
        now = time.monotonic()
        if tf is None:
            tf = now
            u.settimeout(idle_s)
        tl = now
        dgrams += 1
        nbytes += len(data)
        if len(data) >= 8:
            fno, fidx = struct.unpack_from(">II", data, 0)
            seen.setdefault(fno, set()).add(fidx)
    u.close()
    ok = sum(1 for v in seen.values() if len(v) == frag_cnt)
    span_s = max(0.001, (tl - tf)) if (tf is not None and tl is not None and tl > tf) else 0.001
    return {
        "frames_ok": ok, "expected_frames": frames,
        "loss_pct": round(100.0 * (frames - ok) / frames, 2),
        "dgrams": dgrams, "expected_dgrams": expected_dgrams,
        "bytes": nbytes, "span_s": round(span_s, 2),
        "rx_kbs": round((nbytes / 1024.0) / span_s, 2),
        "pps": round(dgrams / span_s, 1),
        "payload_mbps": round((nbytes * 8.0) / span_s / 1e6, 3),
        "wire_mbps": round(((nbytes + dgrams * 28) * 8.0) / span_s / 1e6, 3),
    }


def _wifi_roce_run(esp_ip: str, frames: int, frame_size: int, pmtu: int, sleep_ms: int, delay_ms: int = 1500, max_s: float = 150.0) -> dict:
    trigger = f"ROCE:{frames}:{frame_size}:{pmtu}:{sleep_ms}:{delay_ms}"
    _send_trigger(esp_ip, trigger, local_port=ROCE_PORT)
    cmd = [
        str(HML_HOST_ROCE), "--port", str(ROCE_PORT),
        "--window-base", "0x100000", "--window-len", "65536",
        "--frame-size", str(frame_size), "--rkey", "0xdeadbeef", "--qp", "0x1234",
        "--frames", str(frames), "--verbose",
    ]
    _, out, err, span_s, cpu_s, rss_kb = _run_receiver_live(cmd, idle_s=3.5, max_s=max_s, start_grace_s=6.0)
    combined = out + "\n" + err
    m_st = re.search(
        r"stats pkts=(\d+) icrc_err=(\d+) writes=(\d+) bytes=(\d+) eof_frames=(\d+) "
        r"psn_gaps=(\d+) proto_err=(\d+) meta_drops=(\d+)",
        combined,
    )
    m_ho = re.search(r"host frames=(\d+) bytes=(\d+) bad_len=(\d+) bad_crc=(\d+)", combined)
    ok = int(m_ho.group(1)) if m_ho else 0
    nbytes = int(m_ho.group(2)) if m_ho else 0
    pkts = int(m_st.group(1)) if m_st else 0
    expected_pkts = frames * ((frame_size + pmtu - 1) // pmtu + 1)
    wire_bytes = nbytes + pkts * (60 + 28)
    return {
        "frames_ok": ok, "expected_frames": frames,
        "loss_pct": round(100.0 * (frames - ok) / frames, 2),
        "pkts": pkts, "expected_pkts": expected_pkts,
        "icrc_err": int(m_st.group(2)) if m_st else -1,
        "proto_err": int(m_st.group(7)) if m_st else -1,
        "psn_gaps": int(m_st.group(6)) if m_st else -1,
        "meta_drops": int(m_st.group(8)) if m_st else -1,
        "bad_len": int(m_ho.group(3)) if m_ho else -1,
        "bad_crc": int(m_ho.group(4)) if m_ho else -1,
        "bytes": nbytes, "span_s": round(span_s, 2),
        "rx_kbs": round((nbytes / 1024.0) / span_s, 2),
        "pps": round(pkts / span_s, 1),
        "payload_mbps": round((nbytes * 8.0) / span_s / 1e6, 3),
        "wire_mbps": round((wire_bytes * 8.0) / span_s / 1e6, 3),
        "cpu_pct": round(100.0 * cpu_s / span_s, 2),
        "rss_kb": rss_kb,
    }


def _run_wifi_only_suite(esp_ip: str) -> int:
    pong_start = _send_trigger(esp_ip, "PING", expect_pong=True)
    print(f"{_bar(5)} ESP8266EX Wi-Fi full-scale campaign start: {esp_ip} PING -> {pong_start}", flush=True)

    print(f"\n{_bar(15)} Stage 1/4: T0 HML v1 UDP vs Raw UDP full sweep (80 MHz)", flush=True)
    # 1024 B x 250 ceiling
    h = _wifi_hml_run(esp_ip, 250, 1024, 0, max_s=25.0)
    print(f"  [HML 1024B sl= 0] ok={h['frames_ok']}/250 loss={h['loss_pct']:5.2f}% span={h['span_s']:5.2f}s pps={h['pps']:6.1f} rx={h['rx_kbs']:6.1f}KB/s wire={h['wire_mbps']:.3f}Mbps cpu={h['cpu_pct']:4.2f}% rss={h['rss_kb']}KB gaps={h['gaps']} crc={h['crc_fail']} proto={h['proto_fail']}", flush=True)
    time.sleep(0.6)
    r = _wifi_raw_run(esp_ip, 250, 1024, 0)
    print(f"  [RAW 1024B sl= 0] ok={r['frames_ok']}/250 loss={r['loss_pct']:5.2f}% span={r['span_s']:5.2f}s pps={r['pps']:6.1f} rx={r['rx_kbs']:6.1f}KB/s wire={r['wire_mbps']:.3f}Mbps", flush=True)
    time.sleep(0.6)

    # 4096 B x 150 (450 datagrams)
    for sl in (20, 10, 5, 2, 0):
        h = _wifi_hml_run(esp_ip, 150, 4096, sl, max_s=35.0)
        print(f"  [HML 4096B sl={sl:2d}] ok={h['frames_ok']:3d}/150 loss={h['loss_pct']:5.2f}% frags={h['frags']}/450 span={h['span_s']:5.2f}s pps={h['pps']:6.1f} rx={h['rx_kbs']:6.1f}KB/s wire={h['wire_mbps']:.3f}Mbps cpu={h['cpu_pct']:4.2f}% rss={h['rss_kb']}KB gaps={h['gaps']} crc={h['crc_fail']} proto={h['proto_fail']}", flush=True)
        time.sleep(0.6)
    for sl in (10, 0):
        r = _wifi_raw_run(esp_ip, 150, 4096, sl)
        print(f"  [RAW 4096B sl={sl:2d}] ok={r['frames_ok']:3d}/150 loss={r['loss_pct']:5.2f}% dgrams={r['dgrams']}/450 span={r['span_s']:5.2f}s pps={r['pps']:6.1f} rx={r['rx_kbs']:6.1f}KB/s wire={r['wire_mbps']:.3f}Mbps", flush=True)
        time.sleep(0.6)

    # 9000 B x 80 (560 datagrams)
    for sl in (20, 10, 0):
        h = _wifi_hml_run(esp_ip, 80, 9000, sl, max_s=35.0)
        print(f"  [HML 9000B sl={sl:2d}] ok={h['frames_ok']:2d}/80  loss={h['loss_pct']:5.2f}% frags={h['frags']}/560 span={h['span_s']:5.2f}s pps={h['pps']:6.1f} rx={h['rx_kbs']:6.1f}KB/s wire={h['wire_mbps']:.3f}Mbps cpu={h['cpu_pct']:4.2f}% rss={h['rss_kb']}KB gaps={h['gaps']} crc={h['crc_fail']} proto={h['proto_fail']}", flush=True)
        time.sleep(0.6)
    for sl in (20, 0):
        r = _wifi_raw_run(esp_ip, 80, 9000, sl)
        print(f"  [RAW 9000B sl={sl:2d}] ok={r['frames_ok']:2d}/80  loss={r['loss_pct']:5.2f}% dgrams={r['dgrams']}/560 span={r['span_s']:5.2f}s pps={r['pps']:6.1f} rx={r['rx_kbs']:6.1f}KB/s wire={r['wire_mbps']:.3f}Mbps", flush=True)
        time.sleep(0.6)

    print(f"\n{_bar(40)} Stage 2/4: T0 HML v1 UDP vs Raw UDP sustained endurance soaks (4096 B)", flush=True)
    hs1 = _wifi_hml_run(esp_ip, 2000, 4096, 10, max_s=130.0)
    print(f"  [HML_SOAK sl=10] ok={hs1['frames_ok']}/2000 loss={hs1['loss_pct']:5.2f}% frags={hs1['frags']}/6000 span={hs1['span_s']:5.2f}s pps={hs1['pps']:6.1f} rx={hs1['rx_kbs']:6.2f}KB/s payload={hs1['payload_mbps']:.3f}Mbps wire={hs1['wire_mbps']:.3f}Mbps cpu={hs1['cpu_pct']:4.2f}% rss={hs1['rss_kb']}KB gaps={hs1['gaps']} drops={hs1['drops']} crc={hs1['crc_fail']} proto={hs1['proto_fail']}", flush=True)
    time.sleep(0.8)
    hs0 = _wifi_hml_run(esp_ip, 1500, 4096, 0, max_s=100.0)
    print(f"  [HML_SOAK sl= 0] ok={hs0['frames_ok']}/1500 loss={hs0['loss_pct']:5.2f}% frags={hs0['frags']}/4500 span={hs0['span_s']:5.2f}s pps={hs0['pps']:6.1f} rx={hs0['rx_kbs']:6.2f}KB/s payload={hs0['payload_mbps']:.3f}Mbps wire={hs0['wire_mbps']:.3f}Mbps cpu={hs0['cpu_pct']:4.2f}% rss={hs0['rss_kb']}KB gaps={hs0['gaps']} drops={hs0['drops']} crc={hs0['crc_fail']} proto={hs0['proto_fail']}", flush=True)
    time.sleep(0.8)
    rs0 = _wifi_raw_run(esp_ip, 2000, 4096, 0)
    print(f"  [RAW_SOAK sl= 0] ok={rs0['frames_ok']}/2000 loss={rs0['loss_pct']:5.2f}% dgrams={rs0['dgrams']}/6000 span={rs0['span_s']:5.2f}s pps={rs0['pps']:6.1f} rx={rs0['rx_kbs']:6.2f}KB/s payload={rs0['payload_mbps']:.3f}Mbps wire={rs0['wire_mbps']:.3f}Mbps", flush=True)
    time.sleep(0.8)

    print(f"\n{_bar(65)} Stage 3/4: T1a IBTA Annex A17 RoCEv2 full sweep (2501 B & 4096 B, PMTU=1024)", flush=True)
    for sl in (10, 0):
        rc = _wifi_roce_run(esp_ip, 200, 2501, 1024, sl, max_s=45.0)
        print(f"  [ROCE 2501B sl={sl:2d}] ok={rc['frames_ok']:3d}/200 loss={rc['loss_pct']:5.2f}% pkts={rc['pkts']}/800 span={rc['span_s']:5.2f}s pps={rc['pps']:6.1f} rx={rc['rx_kbs']:6.1f}KB/s wire={rc['wire_mbps']:.3f}Mbps cpu={rc['cpu_pct']:4.2f}% rss={rc['rss_kb']}KB icrc={rc['icrc_err']} proto={rc['proto_err']} gaps={rc['psn_gaps']} bad_crc={rc['bad_crc']} bad_len={rc['bad_len']}", flush=True)
        time.sleep(0.6)
    for sl in (20, 10, 5, 0):
        rc = _wifi_roce_run(esp_ip, 200, 4096, 1024, sl, max_s=50.0)
        print(f"  [ROCE 4096B sl={sl:2d}] ok={rc['frames_ok']:3d}/200 loss={rc['loss_pct']:5.2f}% pkts={rc['pkts']}/1000 span={rc['span_s']:5.2f}s pps={rc['pps']:6.1f} rx={rc['rx_kbs']:6.1f}KB/s wire={rc['wire_mbps']:.3f}Mbps cpu={rc['cpu_pct']:4.2f}% rss={rc['rss_kb']}KB icrc={rc['icrc_err']} proto={rc['proto_err']} gaps={rc['psn_gaps']} bad_crc={rc['bad_crc']} bad_len={rc['bad_len']}", flush=True)
        time.sleep(0.6)

    print(f"\n{_bar(82)} Stage 4/4: T1a RoCEv2 sustained endurance soaks (1500 x 4096 B = 7500 pkts each)", flush=True)
    rso10 = _wifi_roce_run(esp_ip, 1500, 4096, 1024, 10, max_s=160.0)
    print(f"  [ROCE_SOAK sl=10] ok={rso10['frames_ok']}/1500 loss={rso10['loss_pct']:5.2f}% pkts={rso10['pkts']}/7500 span={rso10['span_s']:5.2f}s pps={rso10['pps']:6.1f} rx={rso10['rx_kbs']:6.2f}KB/s payload={rso10['payload_mbps']:.3f}Mbps wire={rso10['wire_mbps']:.3f}Mbps cpu={rso10['cpu_pct']:4.2f}% rss={rso10['rss_kb']}KB icrc={rso10['icrc_err']} proto={rso10['proto_err']} gaps={rso10['psn_gaps']} bad_crc={rso10['bad_crc']} bad_len={rso10['bad_len']}", flush=True)
    time.sleep(0.8)
    rso0 = _wifi_roce_run(esp_ip, 1500, 4096, 1024, 0, max_s=140.0)
    print(f"  [ROCE_SOAK sl= 0] ok={rso0['frames_ok']}/1500 loss={rso0['loss_pct']:5.2f}% pkts={rso0['pkts']}/7500 span={rso0['span_s']:5.2f}s pps={rso0['pps']:6.1f} rx={rso0['rx_kbs']:6.2f}KB/s payload={rso0['payload_mbps']:.3f}Mbps wire={rso0['wire_mbps']:.3f}Mbps cpu={rso0['cpu_pct']:4.2f}% rss={rso0['rss_kb']}KB icrc={rso0['icrc_err']} proto={rso0['proto_err']} gaps={rso0['psn_gaps']} bad_crc={rso0['bad_crc']} bad_len={rso0['bad_len']}", flush=True)

    pong_end = _send_trigger(esp_ip, "PING", expect_pong=True)
    print(f"\n{_bar(100)} COMPLETE! Final PING -> {pong_end} (started {pong_start})", flush=True)
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="ESP8266 MicroPython+Viper HML UDP benchmark harness")
    ap.add_argument("--port", default="/dev/ttyUSB0")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--connect-wifi", action="store_true")
    ap.add_argument("--upload-only", action="store_true")
    ap.add_argument("--no-upload", action="store_true")
    ap.add_argument("--bench", action="store_true")
    ap.add_argument("--roce", action="store_true")
    ap.add_argument("--full", action="store_true")
    ap.add_argument("--wifi-only", action="store_true")
    ap.add_argument("--soak-seconds", type=int, default=65)
    ap.add_argument("--soak-only", action="store_true")
    ap.add_argument("--soak-size", type=int, default=4096)
    ap.add_argument("--soak-sleep", type=int, default=15)
    ap.add_argument("--soak-frames", type=int, default=0)
    ap.add_argument("--esp-ip", default="")
    args = ap.parse_args()

    if args.wifi_only:
        if not args.esp_ip:
            raise SystemExit("--wifi-only requires --esp-ip <ip>")
        return _run_wifi_only_suite(args.esp_ip)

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

        if args.full:
            print(f"\n{_bar(10)} Stage 1/5: ESP8266EX 80 MHz vs 160 MHz CRC-16/CRC-32 scaling", flush=True)
            _repl_cmd(s, "import machine; machine.freq(80000000)", wait=0.5)
            _run_crc_bench(s)
            _repl_cmd(s, "machine.freq(160000000)", wait=0.5)
            _run_crc_bench(s)
            _start_bench_server(s)
            print("  FREQ -> " + _send_trigger(esp_ip, "FREQ:160", expect_pong=True), flush=True)

            print(f"\n{_bar(25)} Stage 2/5: 160 MHz T0 HML v1 UDP vs Raw UDP sweep", flush=True)
            best_hml_4k = (2, 20.0)
            found_zero_4k = False

            # 1024 B ceiling (200 frames)
            r_h1 = _run_hml_host_capture(s, esp_ip, "HML:200:1024:0:1500:0", 200, 1024, 25.0)
            r_r1 = _run_raw_udp_capture(s, esp_ip, 200, 1024, 0, frag_sleep_ms=0)
            print(
                f"  [HML 1024B fsl=0] ok={r_h1['frames_ok']}/200 loss={r_h1['loss_pct']:.2f}% "
                f"pps={r_h1['pps']:.1f} tx={r_h1.get('esp_goodput_kbs',0):.1f} rx={r_h1['rx_kbs']:.1f}KB/s "
                f"wire={r_h1['wire_mbps']:.3f}Mbps cpu={r_h1['host_cpu_pct']:.2f}% rss={r_h1['host_rss_kb']}KB "
                f"gaps={r_h1['gaps']} crc_fail={r_h1['crc_fail']} ret={r_h1.get('esp_retries',0)} "
                f"err={r_h1.get('esp_errs',0)} esp_free={r_h1.get('esp_free',0)} mem={r_h1.get('esp_mem_free',0)}",
                flush=True,
            )
            print(
                f"  [RAW 1024B fsl=0] ok={r_r1['complete_frames']}/200 loss={r_r1['loss_pct']:.2f}% "
                f"pps={r_r1['pps']:.1f} tx={r_r1['esp_goodput_kbs']:.1f} rx={r_r1['rx_goodput_kbs']:.1f}KB/s "
                f"wire={r_r1['wire_mbps']:.3f}Mbps ret={r_r1['retries']} err={r_r1['errs']} "
                f"esp_free={r_r1['esp_free']} mem={r_r1['esp_mem']}",
                flush=True,
            )

            # 4096 B intra-fragment pacing sweep (100 frames = 300 datagrams)
            for fsl in (0, 1, 2, 3):
                r = _run_hml_host_capture(s, esp_ip, f"HML:100:4096:0:1500:{fsl}", 100, 4096, 25.0)
                print(
                    f"  [HML 4096B fsl={fsl}] ok={r['frames_ok']}/100 loss={r['loss_pct']:.2f}% "
                    f"frags={r['frags_recv']}/300 pps={r['pps']:.1f} tx={r.get('esp_goodput_kbs',0):.1f} "
                    f"rx={r['rx_kbs']:.1f}KB/s wire={r['wire_mbps']:.3f}Mbps cpu={r['host_cpu_pct']:.2f}% "
                    f"rss={r['host_rss_kb']}KB gaps={r['gaps']} crc_fail={r['crc_fail']} "
                    f"ret={r.get('esp_retries',0)} err={r.get('esp_errs',0)} esp_free={r.get('esp_free',0)}",
                    flush=True,
                )
                if not found_zero_4k and r["frames_ok"] == 100 and r["gaps"] == 0 and r["crc_fail"] == 0:
                    best_hml_4k = (fsl, max(5.0, r.get("esp_ms", 2000) / 100.0))
                    found_zero_4k = True
                time.sleep(0.4)
            for fsl in (0, 2):
                rr = _run_raw_udp_capture(s, esp_ip, 100, 4096, 0, frag_sleep_ms=fsl)
                print(
                    f"  [RAW 4096B fsl={fsl}] ok={rr['complete_frames']}/100 loss={rr['loss_pct']:.2f}% "
                    f"dgrams={rr['dgrams_recv']}/300 pps={rr['pps']:.1f} tx={rr['esp_goodput_kbs']:.1f} "
                    f"rx={rr['rx_goodput_kbs']:.1f}KB/s wire={rr['wire_mbps']:.3f}Mbps "
                    f"ret={rr['retries']} err={rr['errs']} esp_free={rr['esp_free']}",
                    flush=True,
                )
                time.sleep(0.4)

            # 9000 B intra-fragment pacing sweep (50 frames = 350 datagrams)
            for fsl in (0, 2, 3):
                r = _run_hml_host_capture(s, esp_ip, f"HML:50:9000:0:1500:{fsl}", 50, 9000, 30.0)
                print(
                    f"  [HML 9000B fsl={fsl}] ok={r['frames_ok']}/50 loss={r['loss_pct']:.2f}% "
                    f"frags={r['frags_recv']}/350 pps={r['pps']:.1f} tx={r.get('esp_goodput_kbs',0):.1f} "
                    f"rx={r['rx_kbs']:.1f}KB/s wire={r['wire_mbps']:.3f}Mbps cpu={r['host_cpu_pct']:.2f}% "
                    f"rss={r['host_rss_kb']}KB gaps={r['gaps']} crc_fail={r['crc_fail']} "
                    f"ret={r.get('esp_retries',0)} err={r.get('esp_errs',0)} esp_free={r.get('esp_free',0)}",
                    flush=True,
                )
                time.sleep(0.4)
            for fsl in (0, 2):
                rr = _run_raw_udp_capture(s, esp_ip, 50, 9000, 0, frag_sleep_ms=fsl)
                print(
                    f"  [RAW 9000B fsl={fsl}] ok={rr['complete_frames']}/50 loss={rr['loss_pct']:.2f}% "
                    f"dgrams={rr['dgrams_recv']}/350 pps={rr['pps']:.1f} tx={rr['esp_goodput_kbs']:.1f} "
                    f"rx={rr['rx_goodput_kbs']:.1f}KB/s wire={rr['wire_mbps']:.3f}Mbps "
                    f"ret={rr['retries']} err={rr['errs']} esp_free={rr['esp_free']}",
                    flush=True,
                )
                time.sleep(0.4)

            # Stage 3: T0 UDP >=65s sustained soak
            fsl_u, mpf_u = best_hml_4k
            n_u = min(6000, max(500, int((args.soak_seconds * 1000.0) / mpf_u) + 1))
            est_u = n_u * mpf_u / 1000.0
            print(
                f"\n{_bar(45)} Stage 3/5: T0 HML v1 UDP soak ({n_u} x 4096 B = {n_u*3} dgrams, fsl={fsl_u}ms, est ~{est_u:.1f}s)",
                flush=True,
            )
            ru = _run_hml_host_capture(s, esp_ip, f"HML:{n_u}:4096:0:1500:{fsl_u}", n_u, 4096, est_u + 35.0)
            print(
                f"  T0_SOAK: ok={ru['frames_ok']}/{n_u} loss={ru['loss_pct']:.2f}% "
                f"frags={ru['frags_recv']}/{n_u*3} gaps={ru['gaps']} drops={ru['frames_dropped']} "
                f"crc_fail={ru['crc_fail']} proto_fail={ru['proto_fail']} esp_s={ru.get('esp_ms',0)/1000.0:.2f}s "
                f"pps={ru['pps']:.1f} tx={ru.get('esp_goodput_kbs',0):.2f} rx={ru['rx_kbs']:.2f}KB/s "
                f"payload={ru['payload_mbps']:.3f}Mbps wire={ru['wire_mbps']:.3f}Mbps "
                f"cpu={ru['host_cpu_pct']:.2f}% rss={ru['host_rss_kb']}KB "
                f"ret={ru.get('esp_retries',0)} err={ru.get('esp_errs',0)} "
                f"esp_free={ru.get('esp_free',0)} mem={ru.get('esp_mem_free',0)}",
                flush=True,
            )

            # Stage 4: T1a RoCEv2 sweep + >=65s sustained soak
            print(f"\n{_bar(65)} Stage 4/5: 160 MHz T1a IBTA Annex A17 RoCEv2 sweep & >=65s soak", flush=True)
            best_roce_4k = (2, 40.0)
            found_zero_r = False
            for sz, nfr, fsls in ((2501, 100, (0, 1, 2)), (4096, 100, (0, 1, 2))):
                for fsl in fsls:
                    rr = _run_roce_host_capture(
                        s, esp_ip, nfr, sz, 1024, 0, timeout_s=30.0, frag_sleep_ms=fsl
                    )
                    print(
                        f"  [ROCE {sz}B fsl={fsl}] ok={rr['frames_ok']}/{nfr} loss={rr['loss_pct']:.2f}% "
                        f"pkts={rr['pkts']}/{rr['expected_pkts']} pps={rr['pps']:.1f} "
                        f"tx={rr['tx_kbs']:.1f} rx={rr['rx_kbs']:.1f}KB/s wire={rr['wire_mbps']:.3f}Mbps "
                        f"cpu={rr['host_cpu_pct']:.2f}% rss={rr['host_rss_kb']}KB "
                        f"icrc={rr['icrc_err']} proto={rr['proto_err']} gaps={rr['psn_gaps']} "
                        f"bad_crc={rr['bad_crc']} bad_len={rr['bad_len']} "
                        f"ret={rr['retries']} err={rr['errs']} esp_free={rr['esp_free']} mem={rr['mem']}",
                        flush=True,
                    )
                    if sz == 4096 and not found_zero_r and rr["frames_ok"] == nfr and rr["icrc_err"] == 0 and rr["psn_gaps"] == 0:
                        best_roce_4k = (fsl, max(10.0, rr["esp_ms"] / nfr))
                        found_zero_r = True
                    time.sleep(0.4)

            fsl_r, mpf_r = best_roce_4k
            n_r = min(4000, max(300, int((args.soak_seconds * 1000.0) / mpf_r) + 1))
            est_r = n_r * mpf_r / 1000.0
            print(
                f"  [ROCE_SOAK] {n_r} x 4096 B ({n_r*5} pkts, fsl={fsl_r}ms, est ~{est_r:.1f}s)...",
                flush=True,
            )
            rso = _run_roce_host_capture(
                s, esp_ip, n_r, 4096, 1024, 0, timeout_s=est_r + 35.0, frag_sleep_ms=fsl_r
            )
            print(
                f"  ROCE_SOAK: ok={rso['frames_ok']}/{n_r} loss={rso['loss_pct']:.2f}% "
                f"pkts={rso['pkts']}/{rso['expected_pkts']} esp_s={rso['esp_ms']/1000.0:.2f}s "
                f"pps={rso['pps']:.1f} tx={rso['tx_kbs']:.2f} rx={rso['rx_kbs']:.2f}KB/s "
                f"payload={rso['payload_mbps']:.3f}Mbps wire={rso['wire_mbps']:.3f}Mbps "
                f"cpu={rso['host_cpu_pct']:.2f}% rss={rso['host_rss_kb']}KB "
                f"icrc={rso['icrc_err']} proto={rso['proto_err']} gaps={rso['psn_gaps']} "
                f"bad_crc={rso['bad_crc']} bad_len={rso['bad_len']} "
                f"ret={rso['retries']} err={rso['errs']} esp_free={rso['esp_free']} mem={rso['mem']}",
                flush=True,
            )

            # Stage 5: Live physical ESP8266 mid-stream reboot recovery test
            print(f"\n{_bar(90)} Stage 5/5: Physical ESP8266 mid-stream reboot recovery (20 + reset + 20)", flush=True)
            reb = _run_reboot_recovery_test(s, esp_ip)
            print(f"  REBOOT_RECOVERY: {reb}", flush=True)
            print(f"\n{_bar(100)} Full benchmark campaign complete!", flush=True)
            return 0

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
