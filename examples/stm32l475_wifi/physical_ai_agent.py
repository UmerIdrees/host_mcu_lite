#!/usr/bin/env python3
"""Physical AI agent for STM32L475VGT6 (B-L475E-IOT01A + ISM43362 Wi-Fi + LSM6DSL).

Demonstrates two live Physical AI workflows on top of host_mcu_lite (hml):

1. Natural-Language -> C11 Firmware Policy -> Cross-Compile -> Flash -> Verify
   Parses a plain-English hardware command, regenerates physical_ai_policy.h,
   builds with arm-none-eabi-gcc, optionally flashes via ST-LINK/V2.1 mass
   storage (DIS_L4IOT), and verifies the booted policy and LSM6DSL CTRL1_XL
   hardware register readback over UART.

2. Live Wi-Fi Closed-Loop Sense -> Decide -> Actuate (Zero Re-Flash)
   Receives live physical LSM6DSL 6-axis IMU frames via HmlDLPackReceiver
   (C11 hml_reasm + DLPack -> NumPy), evaluates real tilt angle and vibration
   RMS, sends live Wi-Fi UDP actuation commands (ACT:LED2 / ACT:IMU) back to
   the STM32 on port 55102, verifies CTRL1_XL hardware register readback, and
   confirms rescaled accelerometer physics (|a| ~ 1.0 g) on a second burst.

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
import subprocess
import sys
import time
from typing import Any

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parents[1]
POLICY_HEADER = SCRIPT_DIR / "physical_ai_policy.h"
BIN_PATH = SCRIPT_DIR / "build" / "stm32l475_hml_wifi.bin"
PY_BRIDGE = REPO_ROOT / "build" / "examples" / "holoscan_operator" / "libhml_py_bridge.so"
DEFAULT_LOG_PATH = SCRIPT_DIR / "data" / "physical_ai_demo_log.json"

DATA_PORT = 55101
TRIGGER_PORT = 55102

ALLOWED_ODR_HZ = (104, 208, 416, 833)
ALLOWED_FS_G = (2, 4, 8, 16)
BLINK_MIN_MS = 50
BLINK_MAX_MS = 5000
TILT_MIN_DEG = 3.0
TILT_MAX_DEG = 85.0

# LSM6DSL datasheet CTRL1_XL (0x10) encoding (FS_XL[3:2] is non-monotonic).
_ODR_BITS = {104: 0x40, 208: 0x50, 416: 0x60, 833: 0x70}
_FS_BITS = {2: 0x00, 16: 0x04, 4: 0x08, 8: 0x0C}


def expected_ctrl1_xl(odr_hz: int, fs_g: int) -> int:
    """Return the exact LSM6DSL CTRL1_XL (0x10) register byte for (odr_hz, fs_g)."""
    if odr_hz not in _ODR_BITS:
        raise ValueError(f"Unsupported ODR {odr_hz} Hz; allowed: {ALLOWED_ODR_HZ}")
    if fs_g not in _FS_BITS:
        raise ValueError(f"Unsupported FS +/-{fs_g} g; allowed: {ALLOWED_FS_G}")
    return _ODR_BITS[odr_hz] | _FS_BITS[fs_g]


def _nearest_allowed(val: int, allowed: tuple[int, ...]) -> int:
    return min(allowed, key=lambda x: (abs(x - val), x))


def _slugify(text: str, max_len: int = 28) -> str:
    tokens = re.findall(r"[a-z0-9]+", text.lower())
    stop = {"the", "a", "an", "to", "at", "on", "in", "of", "and", "or", "when", "for", "with"}
    kept = [t for t in tokens if t not in stop][:4]
    if not kept:
        kept = ["custom", "policy"]
    slug = "_".join(kept)[:max_len].strip("_")
    if not slug or slug[0].isdigit():
        slug = "p_" + slug
    return slug


def parse_nl_policy(prompt: str) -> dict[str, Any]:
    """Deterministically parse a plain-English hardware command into a safe policy."""
    low = prompt.lower()
    notes: list[str] = []

    odr_hz = 416
    m_odr = re.search(r"(\d+)\s*hz\b", low)
    if m_odr:
        raw_odr = int(m_odr.group(1))
        if raw_odr in ALLOWED_ODR_HZ:
            odr_hz = raw_odr
        else:
            odr_hz = _nearest_allowed(raw_odr, ALLOWED_ODR_HZ)
            notes.append(f"clamped odr_hz {raw_odr} -> {odr_hz} (allowed {ALLOWED_ODR_HZ})")

    fs_g = 2
    m_fs = re.search(r"(?:\+/-|±|\+-)\s*(\d+)\s*g\b", low)
    if not m_fs:
        m_fs = re.search(r"\b(\d+)\s*g\s*(?:range|scale|fs)?\b", low)
    if m_fs:
        raw_fs = int(m_fs.group(1))
        if raw_fs in ALLOWED_FS_G:
            fs_g = raw_fs
        else:
            fs_g = _nearest_allowed(raw_fs, ALLOWED_FS_G)
            notes.append(f"clamped fs_g {raw_fs} -> {fs_g} (allowed {ALLOWED_FS_G})")

    tilt_deg = 25.0
    m_tilt = re.search(
        r"(?:tilt\s*(?:>|>=|above|over|exceeds?)\s*(\d+(?:\.\d+)?)|(\d+(?:\.\d+)?)\s*(?:deg(?:rees?)?|°))",
        low,
    )
    if m_tilt:
        raw_tilt = float(m_tilt.group(1) or m_tilt.group(2))
        clamped_tilt = max(TILT_MIN_DEG, min(TILT_MAX_DEG, raw_tilt))
        if clamped_tilt != raw_tilt:
            notes.append(f"clamped tilt_thresh_deg {raw_tilt} -> {clamped_tilt}")
        tilt_deg = clamped_tilt

    blink_ms = 250
    m_blink = re.search(r"(\d+)\s*ms\b", low)
    if m_blink:
        raw_ms = int(m_blink.group(1))
        clamped_ms = max(BLINK_MIN_MS, min(BLINK_MAX_MS, raw_ms))
        if clamped_ms != raw_ms:
            notes.append(f"clamped blink_ms {raw_ms} -> {clamped_ms}")
        blink_ms = clamped_ms
    elif "fast" in low and "blink" in low:
        blink_ms = 120
    elif "slow" in low and "blink" in low:
        blink_ms = 600

    ld1_default = 0
    if re.search(r"\bld1\s*(?:=|on|enable|high)\b", low):
        ld1_default = 1
    elif re.search(r"\bld1\s*(?:=|off|disable|low)\b", low):
        ld1_default = 0

    auto_guard = 1
    if re.search(r"\bguard\s*(?:=|off|disable|0)\b", low) or "disable guard" in low:
        auto_guard = 0
    elif re.search(r"\bguard\s*(?:=|on|enable|1)\b", low):
        auto_guard = 1

    name = f"{_slugify(prompt, 20)}_{odr_hz}hz"
    ctrl1 = expected_ctrl1_xl(odr_hz, fs_g)
    return {
        "name": name,
        "odr_hz": odr_hz,
        "fs_g": fs_g,
        "expected_ctrl1_xl": f"0x{ctrl1:02x}",
        "tilt_thresh_deg": round(tilt_deg, 1),
        "blink_ms": blink_ms,
        "ld1_default": ld1_default,
        "auto_guard": auto_guard,
        "guardrail_notes": notes,
    }


def render_policy_header(policy: dict[str, Any], prompt: str) -> str:
    """Render C11 physical_ai_policy.h content."""
    safe_prompt = prompt.replace("*/", "* /").replace("\n", " ").strip()
    return (
        "#ifndef PHYSICAL_AI_POLICY_H\n"
        "#define PHYSICAL_AI_POLICY_H\n"
        "\n"
        "/* Auto-generated Physical AI firmware policy header.\n"
        f" * Prompt: \"{safe_prompt}\"\n"
        " * Generated by: examples/stm32l475_wifi/physical_ai_agent.py\n"
        " *\n"
        " * Immutable hardware safety guardrails remain enforced in main.c and\n"
        " * lsm6dsl_hts221.c (ODR in {104,208,416,833} Hz, FS in {2,4,8,16} g,\n"
        " * blink period in [50,5000] ms, tilt threshold in [3.0,85.0] deg).\n"
        " */\n"
        "\n"
        f"#define PAI_POLICY_NAME       \"{policy['name']}\"\n"
        f"#define PAI_IMU_ODR_HZ        {policy['odr_hz']}u\n"
        f"#define PAI_IMU_FS_G          {policy['fs_g']}u\n"
        f"#define PAI_TILT_THRESH_DEG   {policy['tilt_thresh_deg']:.1f}f\n"
        f"#define PAI_ALERT_BLINK_MS    {policy['blink_ms']}u\n"
        f"#define PAI_LD1_DEFAULT       {policy['ld1_default']}u\n"
        f"#define PAI_AUTO_GUARD_ENABLE {policy['auto_guard']}u\n"
        "\n"
        "#endif /* PHYSICAL_AI_POLICY_H */\n"
    )


def write_policy_header(policy: dict[str, Any], prompt: str, path: pathlib.Path = POLICY_HEADER) -> pathlib.Path:
    content = render_policy_header(policy, prompt)
    path.write_text(content)
    return path


def _parse_kv_line(line: str) -> dict[str, str]:
    out: dict[str, str] = {}
    for m in re.finditer(r"([a-zA-Z0-9_]+)=([^\s]+)", line):
        out[m.group(1)] = m.group(2)
    return out


def _drain_serial(ser) -> None:
    while ser.read(4096):
        pass


def _uart_cmd(ser, cmd: str, expect: str | tuple[str, ...], timeout: float = 8.0) -> str:
    expects = (expect,) if isinstance(expect, str) else expect
    _drain_serial(ser)
    ser.write((cmd + "\r\n").encode())
    deadline = time.time() + timeout
    buf = ""
    while time.time() < deadline:
        chunk = ser.read(4096)
        if chunk:
            buf += chunk.decode(errors="replace")
            if any(tok in buf for tok in expects):
                break
        else:
            time.sleep(0.03)
    return buf


def _udp_exchange(ip: str, cmd: str, local_port: int = DATA_PORT, timeout: float = 3.0) -> str:
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind(("0.0.0.0", local_port))
    sock.settimeout(timeout)
    try:
        sock.sendto(cmd.encode(), (ip, TRIGGER_PORT))
        data, _ = sock.recvfrom(512)
        return data.decode(errors="replace").strip()
    finally:
        sock.close()


def _detect_mount_dir(explicit: str | None) -> pathlib.Path:
    if explicit:
        return pathlib.Path(explicit)
    user = os.environ.get("USER", "vboxuser")
    return pathlib.Path(f"/run/media/{user}/DIS_L4IOT")


def _wait_for_boot(serial_port: str, timeout: float = 20.0) -> dict[str, str]:
    import serial

    deadline = time.time() + timeout
    buf = ""
    opened_at: float | None = None
    while time.time() < deadline:
        if pathlib.Path(serial_port).exists():
            try:
                with serial.Serial(serial_port, 115200, timeout=0.2) as ser:
                    opened_at = time.time()
                    inner_deadline = min(deadline, opened_at + 12.0)
                    probed = False
                    while time.time() < inner_deadline:
                        chunk = ser.read(4096)
                        if chunk:
                            buf += chunk.decode(errors="replace")
                            if "STM32L475_HML_READY" in buf:
                                status_buf = _uart_cmd(ser, "ACT:STATUS", "ACT_STATUS", timeout=5.0)
                                status_line = next(
                                    (ln.strip() for ln in status_buf.splitlines() if ln.strip().startswith("ACT_STATUS")),
                                    "",
                                )
                                policy_line = next(
                                    (ln.strip() for ln in buf.splitlines() if ln.strip().startswith("PAI_POLICY")),
                                    "",
                                )
                                return {
                                    "policy_line": policy_line,
                                    "status_line": status_line,
                                    "status_kv": json.dumps(_parse_kv_line(status_line)),
                                }
                        else:
                            # If boot banner already scrolled past before serial opened, probe ACT:STATUS.
                            if not probed and (time.time() - opened_at) >= 4.5:
                                probed = True
                                status_buf = _uart_cmd(ser, "ACT:STATUS", "ACT_STATUS", timeout=4.0)
                                status_line = next(
                                    (ln.strip() for ln in status_buf.splitlines() if ln.strip().startswith("ACT_STATUS")),
                                    "",
                                )
                                if status_line:
                                    return {
                                        "policy_line": "(boot banner elapsed before VCP attach)",
                                        "status_line": status_line,
                                        "status_kv": json.dumps(_parse_kv_line(status_line)),
                                    }
                            time.sleep(0.05)
            except serial.SerialException:
                time.sleep(0.2)
        else:
            time.sleep(0.2)
    raise RuntimeError(f"Timed out waiting for STM32L475_HML_READY on {serial_port} (tail={buf[-200:]!r})")


def _build_firmware() -> dict[str, Any]:
    proc = subprocess.run(
        ["make", "-C", str(SCRIPT_DIR)],
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        raise RuntimeError(f"Firmware build failed:\n{proc.stdout}\n{proc.stderr}")
    warnings = [ln for ln in (proc.stdout + "\n" + proc.stderr).splitlines() if "warning:" in ln]
    bin_bytes = BIN_PATH.stat().st_size if BIN_PATH.exists() else 0
    return {
        "rc": proc.returncode,
        "bin_bytes": bin_bytes,
        "warnings": len(warnings),
        "size_tail": proc.stdout.strip().splitlines()[-4:],
    }


def _flash_firmware(mount_dir: pathlib.Path, serial_port: str) -> dict[str, Any]:
    if not mount_dir.is_dir():
        raise RuntimeError(f"ST-LINK mass-storage drive not mounted at {mount_dir}")
    fail_txt = mount_dir / "FAIL.TXT"
    dst = mount_dir / BIN_PATH.name
    t0 = time.monotonic()
    shutil.copyfile(BIN_PATH, dst)
    subprocess.run(["sync"], check=False)
    time.sleep(2.5)
    if fail_txt.exists():
        raise RuntimeError(f"ST-LINK flash reported FAIL.TXT: {fail_txt.read_text(errors='replace').strip()}")
    boot = _wait_for_boot(serial_port, timeout=22.0)
    elapsed_s = round(time.monotonic() - t0, 2)
    return {"elapsed_s": elapsed_s, **boot}


def synthesize_and_deploy(
    prompt: str,
    flash: bool = False,
    mount_dir: str | None = None,
    serial_port: str = "/dev/ttyACM0",
) -> dict[str, Any]:
    policy = parse_nl_policy(prompt)
    hdr_path = write_policy_header(policy, prompt)
    print(f"[PAI] Prompt   : {prompt}")
    print(
        f"[PAI] Synthesized: name={policy['name']} odr={policy['odr_hz']}Hz "
        f"fs=+/-{policy['fs_g']}g ctrl1_xl={policy['expected_ctrl1_xl']} "
        f"tilt>{policy['tilt_thresh_deg']}deg blink={policy['blink_ms']}ms "
        f"ld1={policy['ld1_default']} guard={policy['auto_guard']}"
    )
    if policy["guardrail_notes"]:
        print(f"[PAI] Guardrails : {'; '.join(policy['guardrail_notes'])}")
    print(f"[PAI] Header   : {hdr_path}")

    build_info = _build_firmware()
    print(f"[PAI] Built    : {build_info['bin_bytes']} B binary, {build_info['warnings']} warnings")

    result: dict[str, Any] = {
        "prompt": prompt,
        "policy": policy,
        "build": build_info,
        "flashed": False,
        "verified": False,
    }

    if flash:
        flash_info = _flash_firmware(_detect_mount_dir(mount_dir), serial_port)
        kv = json.loads(flash_info["status_kv"])
        ok_name = kv.get("policy") == policy["name"]
        ok_ctrl1 = kv.get("ctrl1_xl", "").lower() == policy["expected_ctrl1_xl"].lower()
        result["flashed"] = True
        result["flash"] = {
            "elapsed_s": flash_info["elapsed_s"],
            "policy_line": flash_info["policy_line"],
            "status_line": flash_info["status_line"],
            "status": kv,
        }
        result["verified"] = bool(ok_name and ok_ctrl1)
        print(f"[PAI] Flashed  : {flash_info['elapsed_s']}s | {flash_info['status_line']}")
        if not result["verified"]:
            raise RuntimeError(
                f"Hardware readback mismatch: expected policy={policy['name']} "
                f"ctrl1_xl={policy['expected_ctrl1_xl']}, got {kv}"
            )
        print(f"[PAI] Verified : policy={kv['policy']} ctrl1_xl={kv['ctrl1_xl']} alert={kv.get('alert')} tilt={kv.get('tilt')}deg")

    return result


def _analyze_imu_burst(arr_u8_frames: list[Any]) -> dict[str, Any]:
    import numpy as np

    chunks = [np.frombuffer(bytes(a), dtype="<f4").reshape(-1, 6) for a in arr_u8_frames if len(a) >= 24]
    if not chunks:
        raise RuntimeError("No IMU samples received over DLPack")
    data = np.concatenate(chunks, axis=0)
    ax, ay, az = data[:, 0], data[:, 1], data[:, 2]
    gyro = data[:, 3:6]
    amag = np.sqrt(ax * ax + ay * ay + az * az)
    cos_t = np.clip(az / np.maximum(amag, 1e-6), -1.0, 1.0)
    tilt_deg = np.degrees(np.arccos(cos_t))
    return {
        "frames": len(chunks),
        "samples": int(data.shape[0]),
        "ax_mean_g": round(float(np.mean(ax)), 4),
        "ay_mean_g": round(float(np.mean(ay)), 4),
        "az_mean_g": round(float(np.mean(az)), 4),
        "amag_mean_g": round(float(np.mean(amag)), 4),
        "amag_std_g": round(float(np.std(amag)), 4),
        "tilt_mean_deg": round(float(np.mean(tilt_deg)), 2),
        "tilt_std_deg": round(float(np.std(tilt_deg)), 2),
        "gyro_peak_dps": round(float(np.max(np.abs(gyro))), 2),
    }


def _receive_imu_dlpack_safe(ip: str, frames: int, samples: int, timeout_ms: int = 12000) -> dict[str, Any]:
    """Trigger IMU burst on DATA_PORT, then bind HmlDLPackReceiver on DATA_PORT."""
    sys.path.insert(0, str(REPO_ROOT / "python"))
    from host_mcu_lite import HmlDLPackReceiver

    frame_bytes = samples * 6 * 4
    lib_path = str(PY_BRIDGE) if PY_BRIDGE.exists() else None

    trig = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    trig.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    trig.bind(("0.0.0.0", DATA_PORT))
    trig.sendto(f"IMU:{frames}:{samples}:800".encode(), (ip, TRIGGER_PORT))
    trig.close()

    t0 = time.monotonic()
    with HmlDLPackReceiver(
        port=DATA_PORT,
        max_frame_bytes=max(65536, frame_bytes * 2),
        tier="cpu",
        lib_path=lib_path,
    ) as rx:
        captured = []
        deadline = time.monotonic() + (timeout_ms / 1000.0)
        while len(captured) < frames and time.monotonic() < deadline:
            arr = rx.poll_numpy(timeout_ms=1000, copy=True)
            if arr is not None:
                captured.append(arr)
        stats = rx.stats()
    metrics = _analyze_imu_burst(captured)
    metrics["rx_elapsed_s"] = round(time.monotonic() - t0, 3)
    metrics["rx_stats"] = stats
    return metrics


def _ensure_wifi(serial_port: str, connect_wifi: bool, spi_br: int) -> str:
    import serial

    with serial.Serial(serial_port, 115200, timeout=0.2) as ser:
        info = _uart_cmd(ser, "INFO", "INFO ", timeout=5.0)
        m_ip = re.search(r"ip=([0-9.]+)", info)
        m_up = re.search(r"wifi=(\d)", info)
        if m_up and m_up.group(1) == "1" and m_ip and m_ip.group(1) != "0.0.0.0":
            ip = m_ip.group(1)
        elif connect_wifi:
            ssid = os.environ.get("STM32_WIFI_SSID", "")
            pw = os.environ.get("STM32_WIFI_PASS", "")
            if not ssid:
                raise RuntimeError("STM32_WIFI_SSID environment variable is required for --connect-wifi")
            join_buf = _uart_cmd(ser, f"WIFI {ssid}\t{pw}", ("WIFI_OK", "WIFI_FAIL"), timeout=35.0)
            m_ok = re.search(r"WIFI_OK ip=([0-9.]+)", join_buf)
            if not m_ok:
                raise RuntimeError(f"Wi-Fi join failed (tail={join_buf[-160:]!r})")
            ip = m_ok.group(1)
        else:
            raise RuntimeError("STM32 is not connected to Wi-Fi; pass --connect-wifi with STM32_WIFI_SSID/STM32_WIFI_PASS")

        spi_buf = _uart_cmd(ser, f"SPI {spi_br}", "SPI_OK", timeout=4.0)
        if "SPI_OK" not in spi_buf:
            raise RuntimeError(f"Failed to set SPI BR={spi_br}")
        return ip


def run_closed_loop(
    serial_port: str = "/dev/ttyACM0",
    connect_wifi: bool = False,
    spi_br: int = 1,
    frames: int = 10,
    samples: int = 64,
    tilt_thresh_deg: float = 15.0,
    force_boost: bool = False,
) -> dict[str, Any]:
    ip = _ensure_wifi(serial_port, connect_wifi=connect_wifi, spi_br=spi_br)
    print(f"[LOOP] Connected to STM32 @ {ip}:{TRIGGER_PORT} (SPI BR={spi_br})")

    status_before_raw = _udp_exchange(ip, "ACT:STATUS")
    status_before = _parse_kv_line(status_before_raw)
    print(f"[LOOP] Before  : {status_before_raw}")

    burst_before = _receive_imu_dlpack_safe(ip, frames=frames, samples=samples)
    print(
        f"[LOOP] Sense 1 : {burst_before['frames']}/{frames} DLPack frames "
        f"({burst_before['samples']} samples), tilt={burst_before['tilt_mean_deg']}deg, "
        f"|a|={burst_before['amag_mean_g']}+/-{burst_before['amag_std_g']}g, "
        f"gyro_peak={burst_before['gyro_peak_dps']}dps"
    )

    triggered = force_boost or (burst_before["tilt_mean_deg"] > tilt_thresh_deg)
    if triggered:
        decision = "TILT_ALERT_BOOST"
        act_led_cmd = "ACT:LED2:BLINK:150"
        act_imu_cmd = "ACT:IMU:833:4"
        expected_reg = f"0x{expected_ctrl1_xl(833, 4):02x}"
    else:
        decision = "NORMAL_STEADY"
        act_led_cmd = "ACT:LED2:ON"
        act_imu_cmd = "ACT:IMU:208:2"
        expected_reg = f"0x{expected_ctrl1_xl(208, 2):02x}"

    ack_led = _udp_exchange(ip, act_led_cmd)
    ack_imu = _udp_exchange(ip, act_imu_cmd)
    print(f"[LOOP] Actuate : {decision} -> {act_led_cmd} => {ack_led} | {act_imu_cmd} => {ack_imu}")

    status_after_raw = _udp_exchange(ip, "ACT:STATUS")
    status_after = _parse_kv_line(status_after_raw)
    print(f"[LOOP] After   : {status_after_raw}")
    if status_after.get("ctrl1_xl", "").lower() != expected_reg:
        raise RuntimeError(f"Expected ctrl1_xl={expected_reg} after actuation, got {status_after}")

    burst_after = _receive_imu_dlpack_safe(ip, frames=frames, samples=samples)
    print(
        f"[LOOP] Sense 2 : {burst_after['frames']}/{frames} DLPack frames "
        f"({burst_after['samples']} samples), tilt={burst_after['tilt_mean_deg']}deg, "
        f"|a|={burst_after['amag_mean_g']}+/-{burst_after['amag_std_g']}g "
        f"(rescaled physics OK={0.85 <= burst_after['amag_mean_g'] <= 1.15})"
    )

    return {
        "device_ip": ip,
        "tilt_thresh_deg": tilt_thresh_deg,
        "decision": decision,
        "status_before_raw": status_before_raw,
        "status_before": status_before,
        "burst_before": burst_before,
        "commands": {
            "led_cmd": act_led_cmd,
            "led_ack": ack_led,
            "imu_cmd": act_imu_cmd,
            "imu_ack": ack_imu,
        },
        "status_after_raw": status_after_raw,
        "status_after": status_after,
        "burst_after": burst_after,
        "physics_verified": bool(0.85 <= burst_after["amag_mean_g"] <= 1.15),
    }


def _wait_for_patterns(serial_port: str, done_tokens: tuple[str, ...], timeout_s: float = 25.0) -> list[str]:
    import serial

    lines: list[str] = []
    deadline = time.time() + timeout_s
    partial = ""
    while time.time() < deadline:
        if not pathlib.Path(serial_port).exists():
            time.sleep(0.15)
            continue
        try:
            with serial.Serial(serial_port, 115200, timeout=0.2) as ser:
                while time.time() < deadline:
                    chunk = ser.read(4096)
                    if chunk:
                        partial += chunk.decode(errors="replace")
                        while "\n" in partial:
                            ln, partial = partial.split("\n", 1)
                            ln = ln.strip()
                            if ln:
                                lines.append(ln)
                                if any(tok in ln for tok in done_tokens):
                                    return lines
                    else:
                        time.sleep(0.03)
        except serial.SerialException:
            time.sleep(0.15)
    return lines


def _build_slot_bin(slot_target: str, prompt: str, fw_version: int, fault_hang: bool = False) -> tuple[dict[str, Any], bytes]:
    policy = parse_nl_policy(prompt)
    write_policy_header(policy, prompt)
    cmd = ["make", "-C", str(SCRIPT_DIR), slot_target, f"FW_VERSION={fw_version}"]
    if fault_hang:
        cmd.append("FAULT_INJECT_HANG=1")
    proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
    if proc.returncode != 0:
        raise RuntimeError(f"make {slot_target} failed:\n{proc.stdout}\n{proc.stderr}")
    bin_file = SCRIPT_DIR / "build" / ("stm32l475_slot_a.bin" if slot_target == "slot-a" else "stm32l475_slot_b.bin")
    return policy, bin_file.read_bytes()


def run_full_library_demo(
    serial_port: str,
    mount_dir: str | None,
    connect_wifi: bool,
    spi_br: int,
    frames: int,
    samples: int,
) -> dict[str, Any]:
    sys.path.insert(0, str(SCRIPT_DIR))
    import hml_ota_ctrl as ota
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

    result: dict[str, Any] = {
        "board": "STMicroelectronics B-L475E-IOT01A",
        "mcu": "STM32L475VGT6 (ARM Cortex-M4F @ 80 MHz, 1 MB Dual-Bank Flash)",
        "sensor": "LSM6DSL 6-axis IMU (I2C2 0x6A) + HTS221 (0x5F)",
        "timestamp_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
    }

    # 1. Generate local gitignored Ed25519 + PSK keys and build factory image.
    key_info = ota.generate_keys(force=False)
    priv, _pub, psk = ota.load_keys()
    prompt_a = "Read LSM6DSL at 416 Hz +-2g, blink LD2 at 400 ms when tilt exceeds 60 degrees"
    prompt_b = "Read LSM6DSL at 208 Hz +-4g, blink LD2 at 250 ms when board tilt exceeds 15 degrees"
    policy_a = parse_nl_policy(prompt_a)
    write_policy_header(policy_a, prompt_a)
    factory_path = ota.build_factory_image(fw_version=1, policy_name=policy_a["name"])
    boot_size = (SCRIPT_DIR / "build" / "hml_boot.bin").stat().st_size
    result["keys"] = {"pubkey_prefix": key_info["pubkey_prefix"], "note": "private key & PSK gitignored in .keys/"}
    result["factory"] = {"boot_bytes": boot_size, "factory_bytes": factory_path.stat().st_size, "policy_a": policy_a}

    print(f"\n[DEMO] [##..................]  10% One-time ST-LINK flash of {boot_size:,} B Ed25519 bootloader + signed Slot A...")
    flash_s = flash_factory_s = ota.flash_factory_stlink(factory_path, _detect_mount_dir(mount_dir))
    boot_lines = _wait_for_patterns(serial_port, ("STM32L475_HML_READY",), timeout_s=20.0)
    if not any("HML_BOOT" in ln for ln in boot_lines):
        # Grab status via UART if banner scrolled past before serial attached.
        import serial
        with serial.Serial(serial_port, 115200, timeout=0.2) as ser:
            st_buf = _uart_cmd(ser, "ACT:STATUS", "ACT_STATUS", timeout=4.0)
            boot_lines.extend(ln.strip() for ln in st_buf.splitlines() if ln.strip())
    print(f"[DEMO] Factory flashed in {flash_s}s | lines={len(boot_lines)}")
    for ln in boot_lines:
        if any(k in ln for k in ("HML_BOOT", "PAI_POLICY", "OTA_CONFIRMED", "ACT_STATUS", "READY")):
            print(f"       {ln}")
    result["factory"]["flash_s"] = flash_s
    result["factory"]["boot_lines"] = boot_lines

    # 2. Join Wi-Fi & run Choice 2: Authenticated Binary HMLC Control + DLPack.
    print("\n[DEMO] [#####...............]  25% Connecting Wi-Fi for Choice 2 (Authenticated HMLC Control)...")
    ip = _ensure_wifi(serial_port, connect_wifi=connect_wifi, spi_br=spi_br)
    client = ota.HmlCtrlClient(ip=ip, psk=psk)
    ok_caps, caps_res = False, client.send_op(ota.HML_OP_GET_CAPS)
    ok_caps = caps_res["ok"]
    print(f"[DEMO] HMLC GET_CAPS ok={ok_caps} payload={caps_res['payload'].hex()}")

    ok_info, ota_info_0, _ = client.read_reg(ota.HML_REG_OTA_INFO)
    print(f"[DEMO] HMLC OTA_INFO ok={ok_info} val=0x{ota_info_0:08x}")

    burst_1 = _receive_imu_dlpack_safe(ip, frames=frames, samples=samples)
    print(f"[DEMO] DLPack Sense 1: {burst_1['frames']}/{frames} frames, tilt={burst_1['tilt_mean_deg']}deg, |a|={burst_1['amag_mean_g']}g")

    # Negative security tests (MUST be rejected with zero state change!).
    ok_noauth, _, r_noauth = client.poke_reg(ota.HML_REG_LD1, 0, authenticated=False)
    ok_badmac, _, r_badmac = client.poke_reg(ota.HML_REG_LD1, 0, corrupt_mac=True)
    # Positive authenticated HMLC control (LD2=BLINK:150 + IMU=833 Hz +-4g).
    ok_bms, bms_val, _ = client.poke_reg(ota.HML_REG_LD2_BLINK_MS, 150)
    ok_ld2, ld2_val, _ = client.poke_reg(ota.HML_REG_LD2_MODE, 2)
    last_good_seq = client.seq - 1
    ok_imu, imu_ctrl1, _ = client.poke_reg(ota.HML_REG_IMU_CFG, (833 << 16) | 4)
    # Replay the previously accepted sequence number!
    ok_replay, _, r_replay = client.poke_reg(ota.HML_REG_IMU_CFG, (104 << 16) | 2, seq_override=last_good_seq)
    ok_rb, ctrl1_rb, _ = client.read_reg(ota.HML_REG_IMU_CTRL1_XL)
    ok_as, auth_stats, _ = client.read_reg(ota.HML_REG_AUTH_STATS)
    auth_ok = (auth_stats >> 20) & 0xFFF
    auth_fail = (auth_stats >> 10) & 0x3FF
    replay_fail = auth_stats & 0x3FF

    print(
        f"[DEMO] HMLC Auth: no_auth_err=0x{r_noauth.get('err_code',0):02x} "
        f"bad_mac_err=0x{r_badmac.get('err_code',0):02x} "
        f"replay_err=0x{r_replay.get('err_code',0):02x} "
        f"ctrl1_xl=0x{ctrl1_rb:02x} stats=(ok={auth_ok},fail={auth_fail},replay={replay_fail})"
    )
    assert not ok_noauth and r_noauth.get("err_code") == ota.HML_CTRL_ERR_NOAUTH
    assert not ok_badmac and r_badmac.get("err_code") == ota.HML_CTRL_ERR_BADMAC
    assert ok_bms and bms_val == 150 and ok_ld2 and ld2_val == 2
    assert ok_imu and imu_ctrl1 == 0x78 and ok_rb and ctrl1_rb == 0x78
    assert not ok_replay and r_replay.get("err_code") == ota.HML_CTRL_ERR_REPLAY

    burst_2 = _receive_imu_dlpack_safe(ip, frames=frames, samples=samples)
    print(f"[DEMO] DLPack Sense 2: {burst_2['frames']}/{frames} frames (833 Hz +-4g), |a|={burst_2['amag_mean_g']}g")

    result["choice2_hmlc_auth"] = {
        "device_ip": ip,
        "caps_ok": ok_caps,
        "sense_before": burst_1,
        "no_auth_rejected": True,
        "no_auth_err": f"0x{r_noauth['err_code']:02x}",
        "bad_mac_rejected": True,
        "bad_mac_err": f"0x{r_badmac['err_code']:02x}",
        "replay_rejected": True,
        "replay_err": f"0x{r_replay['err_code']:02x}",
        "imu_ctrl1_after": f"0x{ctrl1_rb:02x}",
        "auth_stats": {"ok": auth_ok, "auth_fail": auth_fail, "replay_fail": replay_fail},
        "sense_after": burst_2,
        "physics_verified": bool(0.85 <= burst_2["amag_mean_g"] <= 1.15),
    }

    # 3. Choice 3: Wireless Ed25519-Signed HML1 Dual-Bank A/B OTA (NO USB cable!)
    print("\n[DEMO] [##########..........]  50% Building Policy B for Bank 2 (Slot B @ 0x08080200)...")
    policy_b, slot_b_bin = _build_slot_bin("slot-b", prompt_b, fw_version=2, fault_hang=False)

    # 3a. 1-bit tamper rejection over live Wi-Fi!
    print("[DEMO] [###########.........]  55% Test 3a: Pushing 1-bit-tampered image wirelessly (expect REJECT)...")
    tamper_res = ota.ota_push_wireless(
        client, ota.HML_SLOT_B, slot_b_bin, fw_version=2, policy_name=policy_b["name"],
        priv_key=priv, tamper_bit=True,
    )
    print(f"[DEMO] Test 3a result: ok={tamper_res.get('ok')} err={tamper_res.get('err_code', tamper_res)} ({tamper_res.get('transfer_s', 0)}s)")
    assert not tamper_res.get("ok") and tamper_res.get("err_code") == f"0x{ota.HML_CTRL_ERR_BADSIG:02x}"

    # 3b. Wrong-key Ed25519 rejection over live Wi-Fi!
    print("[DEMO] [#############.......]  65% Test 3b: Pushing wrong-key image wirelessly (expect REJECT)...")
    wrong_priv = Ed25519PrivateKey.generate()
    wrong_key_res = ota.ota_push_wireless(
        client, ota.HML_SLOT_B, slot_b_bin, fw_version=2, policy_name=policy_b["name"],
        priv_key=wrong_priv,
    )
    print(f"[DEMO] Test 3b result: ok={wrong_key_res.get('ok')} err={wrong_key_res.get('err_code', wrong_key_res)} ({wrong_key_res.get('transfer_s', 0)}s)")
    assert not wrong_key_res.get("ok") and wrong_key_res.get("err_code") == f"0x{ota.HML_CTRL_ERR_BADSIG:02x}"

    # 3c. Valid Ed25519-signed Policy B -> wireless HML1 push -> reboot into Slot B -> confirm!
    print("[DEMO] [###############.....]  75% Test 3c: Pushing valid signed Policy B over HML1 Wi-Fi -> Slot B...")
    valid_res = ota.ota_push_wireless(
        client, ota.HML_SLOT_B, slot_b_bin, fw_version=2, policy_name=policy_b["name"],
        priv_key=priv,
    )
    print(f"[DEMO] Test 3c commit: ok={valid_res['ok']} {valid_res['total_bytes']:,} B in {valid_res['transfer_s']}s ({valid_res['kbps']} KB/s)")
    assert valid_res["ok"]

    ok_reb, _, _ = client.poke_reg(ota.HML_REG_OTA_REBOOT, ota.HML_OTA_REBOOT_MAGIC)
    assert ok_reb
    slot_b_lines = _wait_for_patterns(serial_port, ("STM32L475_HML_READY",), timeout_s=22.0)
    for ln in slot_b_lines:
        if any(k in ln for k in ("HML_BOOT", "OTA_CONFIRMED", "PAI_POLICY", "READY")):
            print(f"       {ln}")
    assert any("OTA_CONFIRMED slot=B" in ln for ln in slot_b_lines)

    # Reconnect Wi-Fi on freshly booted Slot B (reset HMLC seq counter = 1 after reboot!).
    ip_b = _ensure_wifi(serial_port, connect_wifi=connect_wifi, spi_br=spi_br)
    client_b = ota.HmlCtrlClient(ip=ip_b, psk=psk)
    ok_rb_b, ctrl1_b, _ = client_b.read_reg(ota.HML_REG_IMU_CTRL1_XL)
    ok_inf_b, ota_info_b, _ = client_b.read_reg(ota.HML_REG_OTA_INFO)
    burst_b = _receive_imu_dlpack_safe(ip_b, frames=frames, samples=samples)
    print(
        f"[DEMO] Slot B live: ctrl1_xl=0x{ctrl1_b:02x} ota_info=0x{ota_info_b:08x} "
        f"DLPack={burst_b['frames']}/{frames} |a|={burst_b['amag_mean_g']}g"
    )
    assert ctrl1_b == 0x58

    # 3d. Signed fault-inject HANG image -> wireless HML1 push into inactive Slot A -> IWDG auto-rollback to Slot B!
    print("\n[DEMO] [#################...]  88% Test 3d: Pushing signed FAULT-INJECT HANG image to Slot A (expect IWDG auto-rollback to B)...")
    _, slot_a_hang = _build_slot_bin("slot-a", prompt_a, fw_version=3, fault_hang=True)
    hang_res = ota.ota_push_wireless(
        client_b, ota.HML_SLOT_A, slot_a_hang, fw_version=3, policy_name="fault_inject_hang_v3",
        priv_key=priv, flags=ota.HML_OTA_FLAG_HANG,
    )
    print(f"[DEMO] Test 3d commit: ok={hang_res['ok']} {hang_res['total_bytes']:,} B in {hang_res['transfer_s']}s")
    assert hang_res["ok"]

    t_rb = time.monotonic()
    ok_reb2, _, _ = client_b.poke_reg(ota.HML_REG_OTA_REBOOT, ota.HML_OTA_REBOOT_MAGIC)
    assert ok_reb2
    # Wait ~18s for: boot Slot A trial -> hang -> 8s IWDG fire -> boot rollback to Slot B!
    rb_lines = _wait_for_patterns(serial_port, ("HML_BOOT ROLLBACK",), timeout_s=24.0)
    # Finish reading through STM32L475_HML_READY after rollback
    rb_lines.extend(_wait_for_patterns(serial_port, ("STM32L475_HML_READY",), timeout_s=15.0))
    rb_elapsed_s = round(time.monotonic() - t_rb, 2)
    for ln in rb_lines:
        if any(k in ln for k in ("HML_BOOT", "PAI_FAULT_INJECT", "PAI_POLICY", "READY")):
            print(f"       {ln}")
    rollback_verified = any("HML_BOOT ROLLBACK to slot=B" in ln for ln in rb_lines)
    assert rollback_verified, f"Did not see HML_BOOT ROLLBACK to slot=B in {rb_lines}"

    result["choice3_signed_ota"] = {
        "tamper_rejected": tamper_res,
        "wrong_key_rejected": wrong_key_res,
        "valid_slot_b": {
            **valid_res,
            "policy_b": policy_b,
            "boot_lines": slot_b_lines,
            "ctrl1_xl_after": f"0x{ctrl1_b:02x}",
            "ota_info_after": f"0x{ota_info_b:08x}",
            "dlpack_after": burst_b,
        },
        "iwdg_auto_rollback": {
            "push": hang_res,
            "elapsed_s": rb_elapsed_s,
            "rollback_to_slot_b": rollback_verified,
            "boot_lines": rb_lines,
        },
    }
    print(f"\n[DEMO] [####################] 100% FULL-LIBRARY PHYSICAL AI DEMO PASSED! (IWDG rollback in {rb_elapsed_s}s)")
    return result


def run_selftest() -> int:
    # 1. Exact non-monotonic LSM6DSL CTRL1_XL encoding checks.
    assert expected_ctrl1_xl(104, 16) == 0x44
    assert expected_ctrl1_xl(208, 4) == 0x58
    assert expected_ctrl1_xl(416, 2) == 0x60
    assert expected_ctrl1_xl(833, 4) == 0x78
    assert expected_ctrl1_xl(833, 8) == 0x7C

    # 2. Natural-language parsing checks.
    p_a = parse_nl_policy("Read LSM6DSL at 416 Hz +-2g, blink LD2 at 400 ms when tilt exceeds 25 degrees")
    assert p_a["odr_hz"] == 416
    assert p_a["fs_g"] == 2
    assert p_a["expected_ctrl1_xl"] == "0x60"
    assert p_a["tilt_thresh_deg"] == 25.0
    assert p_a["blink_ms"] == 400
    assert not p_a["guardrail_notes"]

    p_b = parse_nl_policy("Read LSM6DSL at 208 Hz ±4g, blink LD2 at 250 ms when board tilt exceeds 15 degrees, LD1 on")
    assert p_b["odr_hz"] == 208
    assert p_b["fs_g"] == 4
    assert p_b["expected_ctrl1_xl"] == "0x58"
    assert p_b["tilt_thresh_deg"] == 15.0
    assert p_b["blink_ms"] == 250
    assert p_b["ld1_default"] == 1
    assert not p_b["guardrail_notes"]

    # 3. Guardrail clamping checks (out-of-range ODR, FS, tilt, blink period).
    p_c = parse_nl_policy("Set 9999 Hz +-99g, tilt > 1 deg, blink 5 ms, guard off")
    assert p_c["odr_hz"] == 833
    assert p_c["fs_g"] == 16
    assert p_c["tilt_thresh_deg"] == TILT_MIN_DEG
    assert p_c["blink_ms"] == BLINK_MIN_MS
    assert p_c["auto_guard"] == 0
    assert len(p_c["guardrail_notes"]) == 4

    # 4. Header rendering check.
    hdr = render_policy_header(p_b, "Read LSM6DSL at 208 Hz ±4g, tilt > 15 degrees */ injected")
    assert "#define PAI_IMU_ODR_HZ        208u" in hdr
    assert "#define PAI_IMU_FS_G          4u" in hdr
    assert "#define PAI_TILT_THRESH_DEG   15.0f" in hdr
    assert "*/ injected" not in hdr

    # 5. Wire-format HMLC / HML1 OTA self-check.
    sys.path.insert(0, str(SCRIPT_DIR))
    import hml_ota_ctrl as ota
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

    test_psk = b"\x42" * 32
    pkt = ota.build_hml_ctrl_packet(ota.HML_OP_POKE, b"\x00\x00\x00\x10\x03\x41\x00\x04", test_psk, 7)
    assert len(pkt) == 12 + 4 + 8 + 16 + 2
    fr = ota.build_hml1_ota_frame(1, 0, b"A" * 1024, 1)
    assert len(fr) == 28 + 8 + 1024 + 2
    pk_tmp = Ed25519PrivateKey.generate()
    img = ota.sign_ota_image(b"\x01" * 512, ota.HML_SLOT_B, 2, "selftest", priv_key=pk_tmp)
    assert len(img) == ota.HML_OTA_HDR_SIZE + 512

    print("physical_ai_agent selftest PASS (CTRL1_XL, NL parser, guardrails, header gen, HMLC/HML1/Ed25519)")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Physical AI agent for STM32L475VGT6 + host_mcu_lite")
    ap.add_argument("--selftest", action="store_true", help="Run offline parser/guardrail/encoding/OTA wire tests")
    ap.add_argument("--keygen", action="store_true", help="Generate Ed25519 keypair + PSK in gitignored .keys/")
    ap.add_argument("--build-factory", action="store_true", help="Build hml_boot + signed Slot A factory image")
    ap.add_argument("--demo-full-library", action="store_true", help="Run Choice 2 (Auth HMLC) + Choice 3 (Signed HML1 OTA + Rollback)")
    ap.add_argument("--synthesize", type=str, default=None, help="Plain-English policy prompt -> physical_ai_policy.h + build")
    ap.add_argument("--flash", action="store_true", help="Flash synthesized binary to ST-LINK DIS_L4IOT drive")
    ap.add_argument("--mount-dir", type=str, default=None, help="Override DIS_L4IOT mount path")
    ap.add_argument("--serial-port", type=str, default="/dev/ttyACM0", help="ST-LINK VCP serial port")
    ap.add_argument("--closed-loop", action="store_true", help="Run live Wi-Fi DLPack Sense -> Decide -> Actuate loop")
    ap.add_argument("--connect-wifi", action="store_true", help="Join Wi-Fi using STM32_WIFI_SSID / STM32_WIFI_PASS env vars")
    ap.add_argument("--spi-br", type=int, default=1, help="SPI3 baud divider (1 = 20 MHz)")
    ap.add_argument("--frames", type=int, default=10, help="IMU frames per DLPack burst")
    ap.add_argument("--samples", type=int, default=64, help="6-axis samples per IMU frame")
    ap.add_argument("--tilt-thresh", type=float, default=15.0, help="Closed-loop tilt trigger threshold (deg)")
    ap.add_argument("--force-boost", action="store_true", help="Force 833 Hz +/-4g boost branch even if level")
    ap.add_argument("--demo-all", action="store_true", help="Run Policy A -> Policy B -> Closed-Loop live hardware demo")
    ap.add_argument("--log-json", type=str, default=str(DEFAULT_LOG_PATH), help="Path to save sanitized demo JSON log")
    args = ap.parse_args()

    if args.selftest:
        return run_selftest()

    if args.keygen:
        sys.path.insert(0, str(SCRIPT_DIR))
        import hml_ota_ctrl as ota
        print(json.dumps(ota.generate_keys(force=False), indent=2))
        return 0

    if args.build_factory:
        sys.path.insert(0, str(SCRIPT_DIR))
        import hml_ota_ctrl as ota
        ota.build_factory_image()
        return 0

    if args.demo_full_library:
        res = run_full_library_demo(
            serial_port=args.serial_port,
            mount_dir=args.mount_dir,
            connect_wifi=args.connect_wifi,
            spi_br=args.spi_br,
            frames=args.frames,
            samples=args.samples,
        )
        out_path = pathlib.Path(args.log_json)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(res, indent=2) + "\n")
        print(f"[DEMO] Saved sanitized full-library demo log to {out_path}")
        return 0

    report: dict[str, Any] = {
        "board": "STMicroelectronics B-L475E-IOT01A",
        "mcu": "STM32L475VGT6 (ARM Cortex-M4F @ 80 MHz)",
        "sensor": "LSM6DSL 6-axis IMU (I2C2 0x6A) + HTS221 (0x5F)",
        "wifi_module": "ISM43362-M3G-L44-SPI (SPI3)",
        "timestamp_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
    }

    if args.demo_all:
        prompt_a = "Read LSM6DSL at 416 Hz +-2g, blink LD2 at 400 ms when tilt exceeds 60 degrees"
        prompt_b = "Read LSM6DSL at 208 Hz +-4g, blink LD2 at 250 ms when board tilt exceeds 15 degrees"
        report["policy_a"] = synthesize_and_deploy(
            prompt_a, flash=True, mount_dir=args.mount_dir, serial_port=args.serial_port
        )
        report["policy_b"] = synthesize_and_deploy(
            prompt_b, flash=True, mount_dir=args.mount_dir, serial_port=args.serial_port
        )
        report["closed_loop"] = run_closed_loop(
            serial_port=args.serial_port,
            connect_wifi=args.connect_wifi,
            spi_br=args.spi_br,
            frames=args.frames,
            samples=args.samples,
            tilt_thresh_deg=args.tilt_thresh,
            force_boost=args.force_boost,
        )
        out_path = pathlib.Path(args.log_json)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(report, indent=2) + "\n")
        print(f"[PAI] Saved sanitized demo log to {out_path}")
        return 0

    ran_any = False
    if args.synthesize:
        ran_any = True
        report["synthesis"] = synthesize_and_deploy(
            args.synthesize, flash=args.flash, mount_dir=args.mount_dir, serial_port=args.serial_port
        )
    if args.closed_loop:
        ran_any = True
        report["closed_loop"] = run_closed_loop(
            serial_port=args.serial_port,
            connect_wifi=args.connect_wifi,
            spi_br=args.spi_br,
            frames=args.frames,
            samples=args.samples,
            tilt_thresh_deg=args.tilt_thresh,
            force_boost=args.force_boost,
        )
        out_path = pathlib.Path(args.log_json)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(report, indent=2) + "\n")
        print(f"[PAI] Saved sanitized demo log to {out_path}")

    if not ran_any:
        ap.print_help()
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
