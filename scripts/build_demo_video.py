#!/usr/bin/env python3
"""Generate a LinkedIn-ready 1920x1080 H.264 demo video (with burned-in subtitles),
synchronized .srt captions, and a refreshed 960x540 animated README GIF for
Host MCU Lite (hml).

Uses real physical STM32L475VGT6 (B-L475E-IOT01A) LSM6DSL IMU + HTS221 data from
examples/stm32l475_wifi/data/stm32_lsm6dsl_capture.{bin,json}.

Usage:
  python3 scripts/build_demo_video.py --preview-only
  python3 scripts/build_demo_video.py
"""

from __future__ import annotations

import argparse
import json
import math
import pathlib
import shutil
import subprocess
import tempfile
import textwrap
from dataclasses import dataclass

import numpy as np
from PIL import Image, ImageDraw, ImageFont

ROOT = pathlib.Path(__file__).resolve().parents[1]
ASSETS = ROOT / "docs" / "assets"
IMU_DIR = ROOT / "examples" / "stm32l475_wifi" / "data"

W, H = 1920, 1080
FPS = 30
SUB_H = 148
HDR_H = 78

# GitHub-dark studio palette
BG = (13, 17, 23)
BG_SUB = (4, 7, 12)
CARD = (22, 27, 34)
CARD_ALT = (28, 34, 43)
BORDER = (48, 54, 61)
BLUE = (88, 166, 255)
GREEN = (63, 185, 80)
CORAL = (247, 129, 102)
PURPLE = (210, 168, 255)
AMBER = (210, 153, 34)
CYAN = (57, 211, 211)
TXT = (230, 237, 243)
MUTED = (139, 148, 158)
DIM = (92, 101, 112)


def _font(path: str, size: int) -> ImageFont.FreeTypeFont:
    return ImageFont.truetype(path, size)


FONT_BOLD = "/usr/share/fonts/truetype/noto/NotoSans-Bold.ttf"
FONT_REG = "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf"
FONT_TITLE = "/usr/share/fonts/truetype/ubuntu/Ubuntu-B.ttf"
FONT_MONO = "/usr/share/fonts/truetype/noto/NotoSansMono-Regular.ttf"
FONT_MONO_B = "/usr/share/fonts/truetype/noto/NotoSansMono-Bold.ttf"

F_TITLE = _font(FONT_TITLE, 58)
F_H2 = _font(FONT_TITLE, 38)
F_H3 = _font(FONT_BOLD, 28)
F_BODY = _font(FONT_REG, 24)
F_BODY_B = _font(FONT_BOLD, 24)
F_SMALL = _font(FONT_REG, 20)
F_SMALL_B = _font(FONT_BOLD, 20)
F_TINY = _font(FONT_BOLD, 17)
F_SUB = _font(FONT_BOLD, 33)
F_MONO = _font(FONT_MONO, 21)
F_MONO_B = _font(FONT_MONO_B, 21)
F_MONO_SM = _font(FONT_MONO, 18)
F_BIG = _font(FONT_TITLE, 66)
F_MED_NUM = _font(FONT_TITLE, 42)


@dataclass
class Caption:
    start_s: float
    end_s: float
    text: str


@dataclass
class Scene:
    idx: int
    name: str
    start_s: float
    end_s: float
    captions: list[Caption]


SCENES = [
    Scene(
        1,
        "The Problem & Hook",
        0.0,
        9.0,
        [
            Caption(0.0, 4.5, "Streaming high-rate microcontroller sensors into PyTorch shouldn't require heavy middleware."),
            Caption(4.5, 9.0, "Host MCU Lite packs framed UDP, dual CRC-16, loss tracking & DLPack into 1,802 B of pure C11."),
        ],
    ),
    Scene(
        2,
        "Architecture & Wire Format",
        9.0,
        20.0,
        [
            Caption(9.0, 14.5, "A 28-byte HML v1 header frames 1,428 B MTU-safe payloads with dual CRC-16 and reboot recovery."),
            Caption(14.5, 20.0, "Unmodified C11 src/ compiles to 1,802 B Flash / 32 B RAM on ARM Cortex-M4F — zero #ifdef inside src/."),
        ],
    ),
    Scene(
        3,
        "Live Physical STM32 IMU Stream",
        20.0,
        33.0,
        [
            Caption(20.0, 26.5, "Real hardware: STM32L475VGT6 reads onboard LSM6DSL (416 Hz IMU) & HTS221 over 400 kHz I2C2."),
            Caption(26.5, 33.0, "30/30 Wi-Fi frames -> C11 hml_host (0 CRC/I2C errors) & 20/20 live Python DLPack tensors (|a|=1.0135 g)."),
        ],
    ),
    Scene(
        4,
        "Real-Hardware Wi-Fi Benchmarks",
        33.0,
        45.0,
        [
            Caption(33.0, 39.0, "78,245 live 2.4 GHz Wi-Fi packets across two physical MCUs: STM32L475 (C11) & ESP8266EX — 0 corruptions."),
            Caption(39.0, 45.0, "STM32 C11 hits 419.9 KB/s (0.00% loss) bursts & 419.2 KB/s (0.13% loss) soak at just 1-4% host CPU."),
        ],
    ),
    Scene(
        5,
        "Experimental RoCEv2 on an 80 MHz MCU",
        45.0,
        56.0,
        [
            Caption(45.0, 50.5, "Unmodified hml_rocev2.c (3.7 KB) builds IBTA Annex A17 packets + ICRC in 254 µs on an 80 MHz Cortex-M4F."),
            Caption(50.5, 56.0, "28,466 live MCU RoCEv2 packets with 0 ICRC errors — plus live wire interop verified on Linux 6.18 rdma_rxe."),
        ],
    ),
    Scene(
        6,
        "Zero-Copy DLPack to Tesla T4 GPU",
        56.0,
        66.0,
        [
            Caption(56.0, 61.0, "Just four lines of Python bind a UDP port, reassemble fragments, and yield PyTorch DLPack tensors."),
            Caption(61.0, 66.0, "Verified on Colab NVIDIA Tesla T4 (kDLCUDA): 200/200 frames, 100% CNN accuracy, plus real STM32 IMU replay."),
        ],
    ),
    Scene(
        7,
        "Live Physical AI: NL -> Flash & Wi-Fi Control",
        66.0,
        77.0,
        [
            Caption(66.0, 71.5, "Physical AI on real STM32: plain English generates C11 policy, compiles, flashes in 6.1s & verifies CTRL1_XL."),
            Caption(71.5, 77.0, "Closed-loop Wi-Fi DLPack senses 48.4° tilt, blinks LD2 at 150 ms & boosts LSM6DSL live to 833 Hz ±4 g (0x78)."),
        ],
    ),
    Scene(
        8,
        "Honest Engineering & Quickstart",
        77.0,
        86.0,
        [
            Caption(77.0, 81.5, "35/35 CTest, ASan+UBSan+LSan, 17 fuzz/soak suites, and an honest limitations.md — no hype, MIT licensed."),
            Caption(81.5, 86.0, "Try it in 2 minutes: github.com/UmerIdrees/host_mcu_lite  |  Star, fork, or run the Colab T4 notebook."),
        ],
    ),
]

TOTAL_S = SCENES[-1].end_s
TOTAL_FRAMES = int(TOTAL_S * FPS)


def _ease(x: float) -> float:
    x = max(0.0, min(1.0, x))
    return 1.0 - (1.0 - x) ** 3


def _rrect(d: ImageDraw.ImageDraw, xy, r: int, fill=None, outline=None, width: int = 2) -> None:
    d.rounded_rectangle(xy, radius=r, fill=fill, outline=outline, width=width)


def _text_center(d: ImageDraw.ImageDraw, x: float, y: float, s: str, font, fill) -> None:
    bb = d.textbbox((0, 0), s, font=font)
    d.text((x - (bb[2] - bb[0]) / 2, y - (bb[3] - bb[1]) / 2 - bb[1]), s, font=font, fill=fill)


def _badge(d: ImageDraw.ImageDraw, x: int, y: int, label: str, fg, bg) -> int:
    bb = d.textbbox((0, 0), label, font=F_TINY)
    tw, th = bb[2] - bb[0], bb[3] - bb[1]
    pad_x, pad_y = 14, 7
    w = tw + pad_x * 2
    _rrect(d, [x, y, x + w, y + th + pad_y * 2], 14, fill=bg, outline=fg, width=2)
    d.text((x + pad_x, y + pad_y - bb[1]), label, font=F_TINY, fill=fg)
    return x + w + 12


def _mix(c1, c2, t: float):
    t = max(0.0, min(1.0, t))
    return tuple(int(c1[i] + (c2[i] - c1[i]) * t) for i in range(3))


def _load_real_imu():
    meta = json.loads((IMU_DIR / "stm32_lsm6dsl_capture.json").read_text())
    raw = (IMU_DIR / "stm32_lsm6dsl_capture.bin").read_bytes()
    arr = np.frombuffer(raw, dtype="<f4").reshape(-1, 6)
    acc = arr[:, :3]
    gyr = arr[:, 3:]
    amag = np.linalg.norm(acc, axis=1)
    return meta, acc, gyr, amag


IMU_META, IMU_ACC, IMU_GYR, IMU_AMAG = _load_real_imu()
PAI_LOG = json.loads((IMU_DIR / "physical_ai_demo_log.json").read_text())


def _draw_chrome(img: Image.Image, scene: Scene, t: float) -> None:
    d = ImageDraw.Draw(img)
    # Subtle top bar
    d.rectangle([0, 0, W, HDR_H], fill=(10, 14, 20))
    d.line([(0, HDR_H), (W, HDR_H)], fill=BORDER, width=2)

    # Brand mark + title
    _rrect(d, [54, 19, 94, 59], 10, fill=(21, 44, 73), outline=BLUE, width=2)
    _text_center(d, 74, 39, "hml", F_TINY, BLUE)
    d.text((112, 23), "Host MCU Lite", font=F_H3, fill=TXT)
    d.text((322, 28), f"·  {scene.name}", font=F_BODY, fill=MUTED)

    # Right scene counter
    pill = f"SCENE {scene.idx} / {len(SCENES)}"
    bb = d.textbbox((0, 0), pill, font=F_TINY)
    px = W - 54 - (bb[2] - bb[0] + 28)
    _rrect(d, [px, 21, W - 54, 57], 16, fill=CARD_ALT, outline=BORDER, width=2)
    _text_center(d, (px + W - 54) / 2, 39, pill, F_TINY, BLUE)

    # Smooth overall progress line right under top bar
    prog = max(0.0, min(1.0, t / TOTAL_S))
    d.rectangle([0, HDR_H - 3, int(W * prog), HDR_H], fill=BLUE)

    # Bottom burned-in subtitle bar
    sub_top = H - SUB_H
    d.rectangle([0, sub_top, W, H], fill=BG_SUB)
    d.line([(0, sub_top), (W, sub_top)], fill=BORDER, width=2)

    cap_text = ""
    for c in scene.captions:
        if c.start_s <= t <= c.end_s:
            cap_text = c.text
            break
    if cap_text:
        lines = textwrap.wrap(cap_text, width=78)[:2]
        total_h = len(lines) * 44
        cy = sub_top + (SUB_H - total_h) / 2 + 2
        for i, ln in enumerate(lines):
            _text_center(d, W / 2, cy + i * 44 + 18, ln, F_SUB, (250, 252, 255))


def _scene_1(d: ImageDraw.ImageDraw, lt: float, dur: float) -> None:
    p = _ease(lt / 0.8)
    d.text((88, 128), "Getting MCU sensors into PyTorch", font=F_TITLE, fill=TXT)
    d.text((88, 198), "should not mean silent drops or heavy middleware.", font=F_H2, fill=BLUE)

    cards = [
        ("Plain Raw UDP", CORAL, (48, 22, 22), "x", [
            "Silent packet loss & reordering",
            "No framing or payload CRC",
            "Broken frames after board reboot",
            "No direct PyTorch tensor bridge",
        ]),
        ("Heavy Middleware", AMBER, (44, 34, 16), "x", [
            "Large Flash & RAM overhead",
            "Complex broker / daemon setup",
            "Slow bring-up on tiny MCUs",
            "Extra copies before GPU memory",
        ]),
        ("Host MCU Lite (hml)", GREEN, (16, 40, 26), "ok", [
            "1,802 B Flash / 32 B RAM (C11)",
            "Dual CRC-16 + exact gap counts",
            "Auto reboot-safe reassembly",
            "Zero-copy DLPack -> PyTorch/CUDA",
        ]),
    ]
    cw, ch, gap = 550, 390, 46
    x0 = (W - (3 * cw + 2 * gap)) // 2
    y0 = 315
    for i, (title, col, tint, icon, bullets) in enumerate(cards):
        cp = _ease((lt - i * 0.25) / 0.65)
        if cp <= 0.01:
            continue
        x = x0 + i * (cw + gap)
        y = int(y0 + (1.0 - cp) * 35)
        _rrect(d, [x, y, x + cw, y + ch], 20, fill=CARD, outline=col if i == 2 else BORDER, width=3 if i == 2 else 2)
        _rrect(d, [x, y, x + cw, y + 72], 20, fill=tint, outline=col if i == 2 else BORDER, width=2)
        d.rectangle([x + 2, y + 50, x + cw - 2, y + 72], fill=tint)
        d.text((x + 30, y + 20), title, font=F_H3, fill=col)
        for j, b in enumerate(bullets):
            by = y + 106 + j * 64
            ix, iy = x + 38, by + 15
            if icon == "ok":
                d.line([(ix - 8, iy + 1), (ix - 2, iy + 7), (ix + 9, iy - 6)], fill=col, width=4)
            else:
                d.line([(ix - 6, iy - 6), (ix + 6, iy + 6)], fill=col, width=3)
                d.line([(ix - 6, iy + 6), (ix + 6, iy - 6)], fill=col, width=3)
            d.text((x + 62, by), b, font=F_BODY, fill=TXT if i == 2 else (196, 204, 214))

    # Bottom KPI strip
    sp = _ease((lt - 1.2) / 0.7)
    if sp > 0.01:
        kpis = [
            ("1,802 B", "Cortex-M4F Flash", BLUE),
            ("78,245", "Live Wi-Fi Packets", GREEN),
            ("0", "Silent Corruptions", PURPLE),
            ("MIT", "Open Source · Pure C11", CYAN),
        ]
        kx0, kw, kg = 88, 412, 32
        ky = 752
        for i, (val, lbl, col) in enumerate(kpis):
            x = kx0 + i * (kw + kg)
            _rrect(d, [x, ky, x + kw, ky + 122], 16, fill=CARD_ALT, outline=BORDER, width=2)
            _text_center(d, x + kw / 2, ky + 44, val, F_MED_NUM, col)
            _text_center(d, x + kw / 2, ky + 92, lbl, F_SMALL, MUTED)


def _scene_2(d: ImageDraw.ImageDraw, lt: float, dur: float) -> None:
    d.text((88, 122), "Architecture & 28-Byte Wire Protocol", font=F_TITLE, fill=TXT)

    # Pipeline nodes
    nodes = [
        ("STM32L475VGT6", "Cortex-M4F · 80 MHz\n1,802 B C11 Sender", GREEN),
        ("HML v1 / RoCEv2", "UDP 2.4 GHz Wi-Fi\n28 B Hdr + Dual CRC", BLUE),
        ("hml_reasm.c", "Zero #ifdef in src/\nIsolated Stream Slots", PURPLE),
        ("DLPack Pool", "Ref-Counted RAM\nOptional CUDA DMA", CYAN),
        ("PyTorch / AI", "kDLCPU / kDLCUDA\nHoloscan Ready", CORAL),
    ]
    nw, nh, ng = 308, 148, 52
    nx0 = (W - (5 * nw + 4 * ng)) // 2
    ny = 235
    for i, (t1, t2, col) in enumerate(nodes):
        x = nx0 + i * (nw + ng)
        _rrect(d, [x, ny, x + nw, ny + nh], 16, fill=CARD, outline=col, width=3)
        _text_center(d, x + nw / 2, ny + 44, t1, F_H3, col)
        for li, line in enumerate(t2.splitlines()):
            _text_center(d, x + nw / 2, ny + 88 + li * 28, line, F_SMALL, MUTED)
        if i < 4:
            ax1, ax2, ay = x + nw + 6, x + nw + ng - 6, ny + nh // 2
            d.line([(ax1, ay), (ax2, ay)], fill=BORDER, width=5)
            d.polygon([(ax2, ay), (ax2 - 12, ay - 9), (ax2 - 12, ay + 9)], fill=BLUE)
            # Animated glowing packet pulse
            phase = (lt * 1.15 - i * 0.18) % 1.0
            px = ax1 + (ax2 - ax1) * phase
            d.ellipse([px - 7, ay - 7, px + 7, ay + 7], fill=col)

    # Wire format bar
    wy = 435
    _rrect(d, [88, wy, W - 88, wy + 180], 18, fill=CARD, outline=BORDER, width=2)
    d.text((118, wy + 18), "HML v1 UDP DATAGRAM  (MTU-Safe 1,458 B Max — 2.1% Overhead at Full Payload)", font=F_SMALL_B, fill=BLUE)
    segs = [
        ("MAGIC\n4 B", 0.08, PURPLE),
        ("VER/FLG\n2 B", 0.07, BLUE),
        ("STRM\n2 B", 0.06, BLUE),
        ("SEQ\n4 B", 0.08, BLUE),
        ("IDX/CNT\n4 B", 0.08, CYAN),
        ("TS_US\n8 B", 0.11, CYAN),
        ("LEN\n2 B", 0.06, BLUE),
        ("H-CRC\n2 B", 0.07, AMBER),
        ("PAYLOAD  (up to 1,428 B)", 0.28, GREEN),
        ("P-CRC\n2 B", 0.07, AMBER),
    ]
    total_w = W - 236
    sx = 118
    sy, sh = wy + 68, 86
    for lbl, frac, col in segs:
        sw = int(total_w * frac)
        _rrect(d, [sx, sy, sx + sw - 6, sy + sh], 10, fill=_mix(BG, col, 0.22), outline=col, width=2)
        lines = lbl.splitlines()
        if len(lines) == 2:
            _text_center(d, sx + (sw - 6) / 2, sy + 28, lines[0], F_TINY, col)
            _text_center(d, sx + (sw - 6) / 2, sy + 58, lines[1], F_SMALL, TXT)
        else:
            _text_center(d, sx + (sw - 6) / 2, sy + 43, lbl, F_SMALL_B, col)
        sx += sw

    # Exact ARM Cortex-M4F arm-none-eabi-size table card
    ty = 648
    _rrect(d, [88, ty, W - 88, ty + 236], 18, fill=CARD, outline=BORDER, width=2)
    d.text((118, ty + 20), "ARM Cortex-M4F Footprint  (arm-none-eabi-gcc 14.2.1 -Os · unmodified src/)   ·   Flash  |  RAM (.bss)", font=F_SMALL_B, fill=GREEN)
    rows = [
        ("hml_stream.o", "416 B", "0 B", 0.12, BLUE),
        ("hml_transport.o", "160 B", "32 B", 0.05, BLUE),
        ("hml_protocol.o", "692 B", "0 B", 0.19, BLUE),
        ("hml_crc.o", "104 B", "0 B", 0.04, BLUE),
        ("hml_udp.o", "430 B", "0 B", 0.12, GREEN),
        ("T0 Sender Subtotal", "1,802 B", "32 B", 0.49, GREEN),
        ("hml_rocev2.o (+1 KB LUT)", "3,711 B", "12 B", 1.00, PURPLE),
    ]
    for i, (nm, txt_b, bss_b, frac, col) in enumerate(rows):
        if i >= 4:
            rx_base = 990
            ry = ty + 68 + (i - 4) * 52
            d.text((rx_base, ry), nm, font=F_MONO_B if i == 5 else F_MONO, fill=col if i == 5 else TXT)
            d.text((rx_base + 340, ry), f"{txt_b:>7s}  |  {bss_b:>4s}", font=F_MONO_B if i == 5 else F_MONO, fill=col)
            bx = rx_base + 585
            bw = int(205 * frac * _ease((lt - 1.0) / 1.0))
            _rrect(d, [bx, ry + 5, bx + 205, ry + 22], 6, fill=BG)
            if bw > 8:
                _rrect(d, [bx, ry + 5, bx + bw, ry + 22], 6, fill=col)
        else:
            ry = ty + 68 + i * 39
            d.text((118, ry), nm, font=F_MONO, fill=TXT)
            d.text((385, ry), f"{txt_b:>7s}  |  {bss_b:>4s}", font=F_MONO, fill=MUTED)
            bx = 635
            bw = int(280 * frac * _ease((lt - 1.0) / 1.0))
            _rrect(d, [bx, ry + 5, bx + 280, ry + 22], 6, fill=BG)
            if bw > 8:
                _rrect(d, [bx, ry + 5, bx + bw, ry + 22], 6, fill=col)


def _draw_wave_plot(d: ImageDraw.ImageDraw, box, data: np.ndarray, labels, colors, ymin, ymax, title: str, unit: str, cursor: int):
    x0, y0, x1, y1 = box
    _rrect(d, [x0, y0, x1, y1], 16, fill=CARD, outline=BORDER, width=2)
    d.text((x0 + 24, y0 + 16), title, font=F_SMALL_B, fill=TXT)
    # Legend right
    lx = x1 - 24
    for lbl, col in reversed(list(zip(labels, colors))):
        bb = d.textbbox((0, 0), lbl, font=F_TINY)
        tw = bb[2] - bb[0]
        lx -= tw
        d.text((lx, y0 + 19), lbl, font=F_TINY, fill=col)
        lx -= 24
        d.line([(lx, y0 + 28), (lx + 16, y0 + 28)], fill=col, width=4)
        lx -= 18

    px0, py0, px1, py1 = x0 + 78, y0 + 58, x1 - 26, y1 - 38
    _rrect(d, [px0, py0, px1, py1], 8, fill=(11, 15, 21), outline=(36, 42, 51), width=1)
    # Grid lines
    for gi in range(5):
        gy = py0 + (py1 - py0) * gi / 4
        val = ymax - (ymax - ymin) * gi / 4
        d.line([(px0, gy), (px1, gy)], fill=(28, 34, 43), width=1)
        d.text((x0 + 16, gy - 10), f"{val:+.2f}" if abs(ymax) < 2 else f"{val:+.1f}", font=F_MONO_SM, fill=DIM)
    d.text((px0, y1 - 28), f"Real STM32L475 LSM6DSL samples 0..{cursor}  ({unit})", font=F_MONO_SM, fill=MUTED)

    win = min(len(data), 420)
    end = max(2, min(len(data), cursor))
    start = max(0, end - win)
    seg = data[start:end]
    n = len(seg)
    if n < 2:
        return
    step = 2 if n > 200 else 1
    for ch, col in enumerate(colors):
        pts = []
        for idx in range(0, n, step):
            x = px0 + (px1 - px0) * (idx / max(1, win - 1))
            v = float(seg[idx, ch])
            yn = (ymax - v) / (ymax - ymin)
            yn = max(0.02, min(0.98, yn))
            y = py0 + (py1 - py0) * yn
            pts.append((x, y))
        if len(pts) >= 2:
            d.line(pts, fill=col, width=3)


def _scene_3(d: ImageDraw.ImageDraw, lt: float, dur: float) -> None:
    d.text((88, 120), "Live Physical STM32L475 Sensors Over Wi-Fi", font=F_TITLE, fill=TXT)
    cursor = int(80 + _ease(min(1.0, lt / (dur - 0.8))) * (len(IMU_ACC) - 80))

    # Left: Real accelerometer + real gyroscope scrolling plots
    acc4 = np.column_stack([IMU_ACC, IMU_AMAG])
    _draw_wave_plot(
        d, [88, 206, 1180, 540], acc4,
        ["ax", "ay", "az", "|a|"], [CORAL, BLUE, CYAN, GREEN],
        -0.55, 1.25, "LSM6DSL 3-Axis Accelerometer  (416 Hz, ±2 g)", "g", cursor,
    )
    _draw_wave_plot(
        d, [88, 566, 1180, 888], IMU_GYR,
        ["gx", "gy", "gz"], [PURPLE, AMBER, BLUE],
        -4.5, 2.5, "LSM6DSL 3-Axis Gyroscope  (416 Hz, ±250 dps)", "dps", cursor,
    )

    # Right column: live telemetry + terminal card
    rx0, rx1 = 1212, W - 88
    _rrect(d, [rx0, 206, rx1, 470], 16, fill=CARD, outline=GREEN, width=2)
    d.text((rx0 + 26, 224), "B-L475E-IOT01A · I2C2 @ 400 kHz", font=F_SMALL_B, fill=GREEN)
    stats = [
        ("Gravity |a|", "1.0135 ± 0.0011 g", GREEN),
        ("Gyro noise σ", "0.048 – 0.051 dps", PURPLE),
        ("HTS221 Temp", f"{IMU_META['temp_c']:.2f} °C", CORAL),
        ("HTS221 RH", f"{IMU_META['rh_pct']:.2f} %RH", BLUE),
    ]
    for i, (k, v, col) in enumerate(stats):
        sy = 270 + i * 47
        d.text((rx0 + 26, sy), k, font=F_BODY, fill=MUTED)
        d.text((rx0 + 250, sy), v, font=F_BODY_B, fill=col)

    _rrect(d, [rx0, 496, rx1, 888], 16, fill=(10, 14, 20), outline=BORDER, width=2)
    d.text((rx0 + 24, 514), "LIVE VERIFICATION LOG", font=F_TINY, fill=BLUE)
    term_lines = [
        ("$ IMU_TEST", BLUE),
        ("SENSORS lsm6dsl=0x6a hts221=0xbc", TXT),
        ("env_ok=1 temp_c=18.38 rh_pct=61.49", MUTED),
        ("", TXT),
        ("$ hml_host --port 55101 --dump ...", BLUE),
        ("frames_ok=30/30  frags=60/60", GREEN),
        ("bytes=46080  gaps=0  i2c_err=0", GREEN),
        ("crc_fail=0  proto_fail=0  ret=0", GREEN),
        ("", TXT),
        ("$ python3 -m host_mcu_lite --live", BLUE),
        ("PASS: frames=20 bytes=30720", GREEN),
        ("errors=0  active_tier=cpu", GREEN),
    ]
    shown = int(max(1, min(len(term_lines), (lt / 6.0) * len(term_lines) + 2)))
    for i, (ln, col) in enumerate(term_lines[:shown]):
        d.text((rx0 + 24, 550 + i * 27), ln, font=F_MONO_SM, fill=col)


def _scene_4(d: ImageDraw.ImageDraw, lt: float, dur: float) -> None:
    d.text((88, 120), "Real-Hardware 2.4 GHz Wi-Fi Benchmarks", font=F_TITLE, fill=TXT)
    d.text((88, 190), "78,245 live packets verified across two physical MCUs  ·  0 silent corruptions", font=F_BODY, fill=MUTED)

    grow = _ease((lt - 0.25) / 1.4)
    bars = [
        ("STM32L475  Raw UDP  4 KB burst (sl=0)", 714.2, "714.2 KB/s  ·  0.00% loss", DIM),
        ("STM32L475  Raw UDP  4 KB soak (1,500 fr)", 711.5, "711.5 KB/s  ·  0.33% loss", DIM),
        ("ESP8266EX  Raw UDP  4 KB burst (sl=0)", 543.0, "543.0 KB/s  ·  0.67% loss", (110, 118, 129)),
        ("STM32L475  HML v1 C11  4 KB burst (sl=0)", 419.9, "419.9 KB/s  ·  0.00% loss  ·  3.59 Mbps", GREEN),
        ("STM32L475  HML v1 C11  4 KB soak (1,500 fr)", 419.2, "419.2 KB/s  ·  0.13% loss  ·  0 crc_fail", GREEN),
        ("STM32L475  HML v1 C11  9 KB burst (sl=0)", 415.1, "415.1 KB/s  ·  0.00% loss  ·  80/80", BLUE),
        ("STM32L475  RoCEv2 C11  4 KB / 2.5 KB", 409.7, "409.7 KB/s  ·  664.5 pps  ·  0 icrc_err", PURPLE),
        ("ESP8266EX  HML v1 Viper  4 KB burst", 332.7, "332.7 KB/s  ·  0.67% loss  ·  2.84 Mbps", CYAN),
        ("ESP8266EX  RoCEv2 Viper  4 KB burst", 154.3, "154.3 KB/s  ·  125/125 pkts  ·  0 icrc_err", AMBER),
    ]
    max_v = 760.0
    bx0, bar_max = 610, 700
    y0 = 256
    for i, (lbl, val, desc, col) in enumerate(bars):
        ry = y0 + i * 56
        d.text((88, ry + 8), lbl, font=F_SMALL_B if "HML v1 C11" in lbl or "RoCEv2 C11" in lbl else F_SMALL, fill=TXT)
        _rrect(d, [bx0, ry + 4, bx0 + bar_max, ry + 36], 8, fill=CARD, outline=BORDER, width=1)
        bw = int(bar_max * (val / max_v) * grow)
        if bw > 10:
            _rrect(d, [bx0, ry + 4, bx0 + bw, ry + 36], 8, fill=col)
        d.text((bx0 + bar_max + 22, ry + 8), desc, font=F_MONO_SM, fill=col if col != DIM else MUTED)

    # Bottom takeaway strip
    _rrect(d, [88, 774, W - 88, 886], 16, fill=CARD_ALT, outline=GREEN, width=2)
    items = [
        ("23,635 pkts", "STM32L475 Native C11 (20 MHz SPI3)", GREEN),
        ("54,610 pkts", "ESP8266EX MicroPython + Viper", CYAN),
        ("0.86–3.97%", "Host CPU Usage (hml_host)", BLUE),
        ("0", "CRC / Proto / ICRC Corruptions", PURPLE),
    ]
    cw = (W - 176) // 4
    for i, (big, sub, col) in enumerate(items):
        cx = 88 + i * cw + cw / 2
        _text_center(d, cx, 812, big, F_H2, col)
        _text_center(d, cx, 858, sub, F_SMALL, MUTED)


def _scene_5(d: ImageDraw.ImageDraw, lt: float, dur: float) -> None:
    d.text((88, 120), "Experimental: IBTA Annex A17 RoCEv2 on an MCU", font=F_TITLE, fill=TXT)
    d.text((88, 190), "Unmodified src/transports/rocev2/hml_rocev2.c (3,711 B Flash) running on 80 MHz STM32L475", font=F_BODY, fill=MUTED)

    # Live PCAP capture card
    _rrect(d, [88, 250, W - 88, 636], 18, fill=(10, 14, 20), outline=PURPLE, width=2)
    d.text((118, 270), "LIVE CAPTURE:  /tmp/stm32l475_roce_live.pcap  (independently verified via zlib.crc32)", font=F_SMALL_B, fill=PURPLE)
    pcap_lines = [
        "PKT[0] src=192.168.100.139 UC_WRITE_ONLY QP=0x001234 PSN=0x000100 VA=0x100000 DMALen=1024 Pad=0 ICRC=0x1bf28826 [OK]",
        "PKT[1] src=192.168.100.139 UC_WRITE_ONLY QP=0x001234 PSN=0x000101 VA=0x100400 DMALen=1024 Pad=0 ICRC=0x65a51052 [OK]",
        "PKT[2] src=192.168.100.139 UC_WRITE_ONLY QP=0x001234 PSN=0x000102 VA=0x100800 DMALen= 453 Pad=3 ICRC=0x11600903 [OK]",
        "PKT[3] src=192.168.100.139 UC_WRITE_IMM  QP=0x001234 PSN=0x000103 VA=0x1009c5 DMALen=  20 Pad=0 ICRC=0x88056001 [OK]",
        "PKT[4] src=192.168.100.139 UC_WRITE_ONLY QP=0x001234 PSN=0x000104 VA=0x100000 DMALen=1024 Pad=0 ICRC=0xbf0866a6 [OK]",
        "PKT[5] src=192.168.100.139 UC_WRITE_ONLY QP=0x001234 PSN=0x000105 VA=0x100400 DMALen=1024 Pad=0 ICRC=0xc15ffed2 [OK]",
        "PKT[6] src=192.168.100.139 UC_WRITE_ONLY QP=0x001234 PSN=0x000106 VA=0x100800 DMALen= 453 Pad=3 ICRC=0x9bd926da [OK]",
        "PKT[7] src=192.168.100.139 UC_WRITE_IMM  QP=0x001234 PSN=0x000107 VA=0x1009c5 DMALen=  20 Pad=0 ICRC=0xc45f5326 [OK]",
    ]
    n_show = int(max(1, min(len(pcap_lines), (lt / 3.8) * len(pcap_lines) + 1)))
    for i, ln in enumerate(pcap_lines[:n_show]):
        col = GREEN if "UC_WRITE_IMM" in ln else TXT
        d.text((118, 316 + i * 38), ln, font=F_MONO_SM, fill=col)

    # Bottom 3 cards
    cards = [
        ("254.3 µs / packet", "4.03 MB/s full IPv4+UDP+BTH+\nRETH+ICRC build @ 80 MHz", BLUE),
        ("28,466 Live Pkts", "8,156 STM32 + 20,310 ESP8266\n0 icrc_err · 0 proto_err · 0 bad_crc", GREEN),
        ("Linux 6.18 rdma_rxe", "Live kernel Soft-RoCE interop\n--wire udp & --wire raw: 7,503/7,503 B", PURPLE),
    ]
    cw, gap = 550, 47
    x0 = (W - (3 * cw + 2 * gap)) // 2
    for i, (t1, t2, col) in enumerate(cards):
        x = x0 + i * (cw + gap)
        _rrect(d, [x, 672, x + cw, 876], 18, fill=CARD, outline=col, width=2)
        _text_center(d, x + cw / 2, 728, t1, F_H2, col)
        for li, line in enumerate(t2.splitlines()):
            _text_center(d, x + cw / 2, 790 + li * 34, line, F_BODY, MUTED)


def _scene_6(d: ImageDraw.ImageDraw, lt: float, dur: float) -> None:
    d.text((88, 120), "Zero-Copy DLPack -> PyTorch & CUDA Tesla T4", font=F_TITLE, fill=TXT)

    # Left: clean 4-line Python code card
    _rrect(d, [88, 224, 980, 628], 18, fill=(10, 14, 20), outline=BLUE, width=2)
    d.text((118, 246), "PYTHON RECEIVER  (pip install .)", font=F_TINY, fill=BLUE)
    code = [
        ("from host_mcu_lite import HmlDLPackReceiver", PURPLE),
        ("", TXT),
        ("with HmlDLPackReceiver(port=55101, tier=\"auto\") as rx:", TXT),
        ("    tensor = rx.poll_torch(timeout_ms=1000)", GREEN),
        ("    # kDLCPU on CPU  |  kDLCUDA on NVIDIA GPU", MUTED),
        ("    logits = model(tensor.view(torch.float32))", CYAN),
        ("", TXT),
        ("# Thread-safe ref-counted buffer pool:", MUTED),
        ("# tensors stay valid even after rx.close()", AMBER),
    ]
    for i, (ln, col) in enumerate(code):
        d.text((118, 294 + i * 34), ln, font=F_MONO, fill=col)

    # Right: Colab T4 GPU results card
    _rrect(d, [1018, 224, W - 88, 628], 18, fill=CARD, outline=GREEN, width=2)
    d.text((1048, 246), "GOOGLE COLAB · NVIDIA TESLA T4 (CUDA 13.0)", font=F_TINY, fill=GREEN)
    kpis = [
        ("200 / 200", "4 KB UDP frames (0 errors)", GREEN),
        ("gpu_indirect", "cudaHostAlloc -> cudaMemcpyAsync -> kDLCUDA", BLUE),
        ("100.0%", "Live 1D-CNN anomaly accuracy", PURPLE),
        ("Cell 7 Ready", "Replays real STM32 LSM6DSL capture (30/30 CPU OK)", CYAN),
    ]
    for i, (val, desc, col) in enumerate(kpis):
        ry = 296 + i * 80
        d.text((1048, ry), val, font=F_H3, fill=col)
        d.text((1048, ry + 36), desc, font=F_SMALL, fill=MUTED)

    # Bottom honest note card
    _rrect(d, [88, 668, W - 88, 868], 18, fill=CARD_ALT, outline=BORDER, width=2)
    d.text((120, 696), "Honest Scope Note", font=F_H3, fill=AMBER)
    d.text((120, 742), "•  Automated GitHub Actions CI runs CPU-only (kDLCPU); Tesla T4 kDLCUDA run was verified manually in Colab.", font=F_BODY, fill=TXT)
    d.text((120, 782), "•  Colab Cell 7 replays the committed real STM32 IMU dataset over localhost UDP (verified locally on CPU tier).", font=F_BODY, fill=MUTED)
    d.text((120, 822), "•  Physical ConnectX / nvidia-peermem GPUDirect RDMA is NOT yet tested — clearly marked in docs/limitations.md.", font=F_BODY, fill=MUTED)


def _scene_7_physical_ai(d: ImageDraw.ImageDraw, lt: float, dur: float) -> None:
    d.text((88, 118), "Physical AI on STM32L475: Synthesize -> Flash & Live Control", font=F_TITLE, fill=TXT)
    d.text(
        (88, 186),
        "Real B-L475E-IOT01A benchtop demo  ·  immutable MCU safety guardrails  ·  0 edits to C11 core",
        font=F_BODY,
        fill=MUTED,
    )

    pa = PAI_LOG["policy_a"]
    pb = PAI_LOG["policy_b"]
    cl = PAI_LOG["closed_loop"]
    pa_st = pa["flash"]["status"]
    pb_st = pb["flash"]["status"]
    bb = cl["burst_before"]
    ba = cl["burst_after"]

    # Left Card: Loop A — Plain English -> C11 Policy -> ST-LINK Flash
    _rrect(d, [88, 228, 944, 886], 18, fill=CARD, outline=BLUE, width=2)
    d.text((118, 250), "LOOP A · PLAIN ENGLISH -> C11 -> ST-LINK FLASH", font=F_TINY, fill=BLUE)

    # Policy A box
    _rrect(d, [118, 294, 914, 512], 14, fill=(10, 14, 20), outline=GREEN, width=2)
    d.text((142, 312), "POLICY A  (compiled & flashed in " + f"{pa['flash']['elapsed_s']:.2f} s)", font=F_SMALL_B, fill=GREEN)
    _rrect(d, [762, 308, 892, 342], 12, fill=(16, 40, 26), outline=GREEN, width=2)
    _text_center(d, 827, 325, "ALERT = 0", F_TINY, GREEN)
    d.text((142, 354), '"416 Hz +-2g, blink LD2 400 ms, tilt > 60 deg"', font=F_MONO, fill=TXT)
    d.text((142, 396), f"bin: {pa['build']['bin_bytes']:,} B   |   0 compiler warnings", font=F_MONO_SM, fill=MUTED)
    d.text(
        (142, 430),
        f"readback: ctrl1_xl={pa_st['ctrl1_xl']}  ld2={pa_st['ld2']}  tilt={pa_st['tilt']} deg",
        font=F_MONO_SM,
        fill=CYAN,
    )
    d.text(
        (142, 464),
        f"|a|={pa_st['amag']} g   HTS221: {pa_st['temp']} C / {pa_st['rh']} %RH",
        font=F_MONO_SM,
        fill=MUTED,
    )

    # Animated transition arrow between Policy A and Policy B
    mid_x = 260
    arr_col = _mix(MUTED, AMBER, _ease((lt - 0.8) / 0.8))
    d.line([(mid_x, 522), (mid_x, 560)], fill=arr_col, width=4)
    d.polygon([(mid_x - 10, 554), (mid_x + 10, 554), (mid_x, 570)], fill=arr_col)
    d.text((mid_x + 22, 532), "Re-synthesize & re-flash (board unmoved)", font=F_SMALL_B, fill=arr_col)

    # Policy B box
    pb_alpha = _ease((lt - 1.1) / 0.6)
    pb_outline = _mix(BORDER, AMBER, pb_alpha)
    _rrect(d, [118, 578, 914, 796], 14, fill=(10, 14, 20), outline=pb_outline, width=2)
    d.text((142, 596), "POLICY B  (compiled & flashed in " + f"{pb['flash']['elapsed_s']:.2f} s)", font=F_SMALL_B, fill=AMBER)
    _rrect(d, [762, 592, 892, 626], 12, fill=(48, 32, 12), outline=AMBER, width=2)
    _text_center(d, 827, 609, "ALERT = 1", F_TINY, AMBER)
    d.text((142, 638), '"208 Hz +-4g, blink LD2 250 ms, tilt > 15 deg"', font=F_MONO, fill=TXT)
    d.text((142, 680), f"bin: {pb['build']['bin_bytes']:,} B   |   CTRL1_XL: 0x60 -> {pb_st['ctrl1_xl']}", font=F_MONO_SM, fill=AMBER)
    d.text(
        (142, 714),
        f"readback: ctrl1_xl={pb_st['ctrl1_xl']}  ld2={pb_st['ld2']} {pb_st['blink_ms']}ms  tilt={pb_st['tilt']} deg",
        font=F_MONO_SM,
        fill=CYAN,
    )
    d.text(
        (142, 748),
        f"|a|={pb_st['amag']} g  (0.122 mg/LSB rescaling verified)",
        font=F_MONO_SM,
        fill=GREEN,
    )

    # Immutable guardrails strip
    _rrect(d, [118, 814, 914, 862], 12, fill=CARD_ALT, outline=BORDER, width=1)
    d.text(
        (138, 827),
        "Clamps: ODR 104-833Hz | FS 2-16g | blink 50-5000ms | tilt 3-85deg",
        font=F_MONO_SM,
        fill=MUTED,
    )

    # Right Card: Loop B — Live Wi-Fi Closed-Loop (Zero Re-Flash)
    _rrect(d, [976, 228, W - 88, 886], 18, fill=CARD, outline=GREEN, width=2)
    d.text((1006, 250), "LOOP B · LIVE WI-FI CLOSED-LOOP (ZERO RE-FLASH)", font=F_TINY, fill=GREEN)

    # Top hardware status strip: CTRL1_XL switch + animated blinking LD2 LED
    boosted = lt >= 3.2
    _rrect(d, [1006, 294, W - 118, 382], 14, fill=(10, 14, 20), outline=PURPLE if boosted else BORDER, width=2)
    reg_txt = "0x58 -> 0x78" if boosted else "0x58 (208 Hz)"
    reg_col = PURPLE if boosted else CYAN
    d.text((1030, 310), "LSM6DSL CTRL1_XL (I2C2 0x6A)", font=F_TINY, fill=MUTED)
    d.text((1030, 336), f"{reg_txt}   {'833 Hz +-4g' if boosted else '208 Hz +-4g'}", font=F_H3, fill=reg_col)

    # Animated blinking LD2 (PB14) circle
    blink_period = 0.30 if boosted else 0.50
    led_on = int(lt / blink_period) % 2 == 0
    cx, cy = W - 196, 338
    if led_on:
        d.ellipse([cx - 28, cy - 28, cx + 28, cy + 28], fill=(22, 68, 34))
        d.ellipse([cx - 18, cy - 18, cx + 18, cy + 18], fill=GREEN, outline=(210, 255, 220), width=2)
    else:
        d.ellipse([cx - 18, cy - 18, cx + 18, cy + 18], fill=(28, 36, 32), outline=DIM, width=2)
    d.text((W - 372, 314), "LD2 (PB14)", font=F_TINY, fill=MUTED)
    d.text((W - 372, 338), "BLINK 150ms" if boosted else "BLINK 250ms", font=F_SMALL_B, fill=GREEN if led_on else MUTED)

    # Dark live transcript terminal
    _rrect(d, [1006, 404, W - 118, 796], 14, fill=(10, 14, 20), outline=BORDER, width=2)
    d.text((1030, 424), f"VERIFIED TRANSCRIPT  ({cl['device_ip']}:{55102}, SPI3 20 MHz)", font=F_TINY, fill=BLUE)
    term = [
        ("Sense 1 (HmlDLPackReceiver -> NumPy):", BLUE),
        (f"  {bb['frames']}/{bb['frames']} frames ({bb['samples']} samples, errors={bb['rx_stats']['errors']})", GREEN),
        (f"  tilt={bb['tilt_mean_deg']:.2f} deg  |a|={bb['amag_mean_g']:.4f}+/-{bb['amag_std_g']:.4f} g  gyro={bb['gyro_peak_dps']:.2f} dps", TXT),
        ("", TXT),
        (f"Decide: {bb['tilt_mean_deg']:.2f} > {cl['tilt_thresh_deg']:.1f} deg -> {cl['decision']}", AMBER),
        ("TX UDP 55102: ACT:LED2:BLINK:150 -> ACT_OK (150 ms)", CYAN),
        (f"TX UDP 55102: ACT:IMU:833:4      -> ACT_OK ctrl1_xl={cl['status_after']['ctrl1_xl']}", PURPLE),
        ("", TXT),
        ("Sense 2 (post-reconfig, 833 Hz +-4g):", BLUE),
        (f"  {ba['frames']}/{ba['frames']} frames ({ba['samples']} samples, errors={ba['rx_stats']['errors']}, {ba['rx_elapsed_s']:.2f} s)", GREEN),
        (f"  tilt={ba['tilt_mean_deg']:.2f} deg  |a|={ba['amag_mean_g']:.4f}+/-{ba['amag_std_g']:.4f} g", TXT),
        (f"  physics_verified={cl['physics_verified']}  (0.122 mg/LSB OK)", GREEN),
    ]
    n_show = int(max(3, min(len(term), (lt / 5.2) * len(term) + 3)))
    for i, (ln, col) in enumerate(term[:n_show]):
        d.text((1030, 456 + i * 27), ln, font=F_MONO_SM, fill=col)

    # Bottom honest scope strip
    _rrect(d, [1006, 814, W - 118, 862], 12, fill=(38, 28, 14), outline=AMBER, width=1)
    d.text(
        (1030, 827),
        "Benchtop prototype: local ST-LINK flash + unauth LAN UDP 55102",
        font=F_MONO_SM,
        fill=AMBER,
    )


def _scene_8(d: ImageDraw.ImageDraw, lt: float, dur: float) -> None:
    _text_center(d, W / 2, 168, "Built Small. Tested Hard. Documented Honestly.", F_TITLE, TXT)
    _text_center(d, W / 2, 236, "Open-source MIT · Zero #ifdef in src/ · Verified on real silicon", F_H2, BLUE)

    badges = [
        ("35 / 35 CTest PASS", GREEN),
        ("ASan + UBSan + LSan", CYAN),
        ("17 Fuzz & Soak Suites", PURPLE),
        ("78,245 Live Wi-Fi Pkts", BLUE),
        ("Real LSM6DSL IMU", AMBER),
        ("Honest limitations.md", CORAL),
    ]
    bw, bh, gx, gy = 480, 96, 36, 28
    bx0 = (W - (3 * bw + 2 * gx)) // 2
    by0 = 310
    for i, (lbl, col) in enumerate(badges):
        r, c = divmod(i, 3)
        x = bx0 + c * (bw + gx)
        y = by0 + r * (bh + gy)
        _rrect(d, [x, y, x + bw, y + bh], 16, fill=CARD, outline=col, width=2)
        _text_center(d, x + bw / 2, y + bh / 2, lbl, F_H3, col)

    # Quickstart box
    _rrect(d, [240, 586, W - 240, 766], 18, fill=(10, 14, 20), outline=GREEN, width=2)
    d.text((280, 610), "2-MINUTE QUICKSTART  (no hardware, GPU, or root needed)", font=F_TINY, fill=GREEN)
    d.text((280, 650), "git clone https://github.com/UmerIdrees/host_mcu_lite.git", font=F_MONO, fill=TXT)
    d.text((280, 686), "cmake -S . -B build && cmake --build build -j && ctest --test-dir build", font=F_MONO, fill=BLUE)
    d.text((280, 722), "pip install . && hml-dlpack-selftest", font=F_MONO, fill=CYAN)

    # Big CTA URL
    _text_center(d, W / 2, 838, "github.com/UmerIdrees/host_mcu_lite", F_H2, GREEN)


RENDERERS = {
    1: _scene_1,
    2: _scene_2,
    3: _scene_3,
    4: _scene_4,
    5: _scene_5,
    6: _scene_6,
    7: _scene_7_physical_ai,
    8: _scene_8,
}


def render_frame(t: float) -> Image.Image:
    scene = SCENES[-1]
    for sc in SCENES:
        if sc.start_s <= t < sc.end_s:
            scene = sc
            break
    lt = t - scene.start_s
    dur = scene.end_s - scene.start_s

    img = Image.new("RGB", (W, H), BG)
    d = ImageDraw.Draw(img)
    RENDERERS[scene.idx](d, lt, dur)

    # Gentle fade in/out inside content area (keeps header/subtitles steady)
    fade = 1.0
    if lt < 0.25 and scene.idx > 1:
        fade = lt / 0.25
    elif dur - lt < 0.25 and scene.idx < len(SCENES):
        fade = (dur - lt) / 0.25
    if fade < 1.0:
        overlay = Image.new("RGB", (W, H - HDR_H - SUB_H), BG)
        content = img.crop((0, HDR_H, W, H - SUB_H))
        blended = Image.blend(overlay, content, fade)
        img.paste(blended, (0, HDR_H))

    _draw_chrome(img, scene, t)
    return img


def _srt_ts(sec: float) -> str:
    ms = int(round(sec * 1000))
    hh, ms = divmod(ms, 3600_000)
    mm, ms = divmod(ms, 60_000)
    ss, ms = divmod(ms, 1000)
    return f"{hh:02d}:{mm:02d}:{ss:02d},{ms:03d}"


def write_srt(out_path: pathlib.Path) -> None:
    lines = []
    idx = 1
    for sc in SCENES:
        for cap in sc.captions:
            lines.append(str(idx))
            lines.append(f"{_srt_ts(cap.start_s)} --> {_srt_ts(cap.end_s)}")
            lines.extend(textwrap.wrap(cap.text, width=68))
            lines.append("")
            idx += 1
    out_path.write_text("\n".join(lines))
    print(f"Wrote SRT: {out_path} ({idx - 1} cues)")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--preview-only", action="store_true")
    args = ap.parse_args()

    ASSETS.mkdir(parents=True, exist_ok=True)
    if args.preview_only:
        out_dir = pathlib.Path("/tmp/hml_video_preview")
        if out_dir.exists():
            shutil.rmtree(out_dir)
        out_dir.mkdir(parents=True)
        for sc in SCENES:
            mid = sc.start_s + min(4.2, (sc.end_s - sc.start_s) * 0.55)
            im = render_frame(mid)
            p = out_dir / f"scene_{sc.idx}.png"
            im.save(p)
            print(f"Preview: {p} (t={mid:.1f}s)")
        return 0

    srt_path = ASSETS / "hml_linkedin_demo.srt"
    mp4_path = ASSETS / "hml_linkedin_demo.mp4"
    gif_path = ASSETS / "hml_overview.gif"
    write_srt(srt_path)

    tmp_dir = pathlib.Path(tempfile.mkdtemp(prefix="hml_vid_"))
    try:
        print(f"Rendering {TOTAL_FRAMES} frames ({TOTAL_S:.0f}s @ {FPS} fps, {W}x{H})...", flush=True)
        gif_frames: list[Image.Image] = []
        gif_stride = FPS  # 1 frame per second for compact README GIF (~75? use every 2s -> 38 frames!)
        for f in range(TOTAL_FRAMES):
            t = f / FPS
            im = render_frame(t)
            im.save(tmp_dir / f"frame_{f:05d}.png", compress_level=1)
            if f % (FPS * 2) == 0:
                gif_frames.append(im.resize((960, 540), Image.Resampling.LANCZOS).convert("P", palette=Image.Palette.ADAPTIVE, colors=128))
            if (f + 1) % 300 == 0 or f + 1 == TOTAL_FRAMES:
                print(f"  [{f + 1:4d}/{TOTAL_FRAMES}] ({100.0 * (f + 1) / TOTAL_FRAMES:5.1f}%)", flush=True)

        print("Encoding H.264 MP4 via GStreamer (I420 / yuv420p, faststart)...", flush=True)
        gst_cmd = [
            "gst-launch-1.0", "-e",
            "multifilesrc", f"location={tmp_dir}/frame_%05d.png", "index=0",
            f"caps=image/png,framerate={FPS}/1", "!",
            "pngdec", "!",
            "videoconvert", "!",
            "video/x-raw,format=I420", "!",
            "x264enc", "tune=stillimage", "speed-preset=medium", "bitrate=1800", "key-int-max=60", "!",
            "video/x-h264,profile=high", "!",
            "mp4mux", "faststart=true", "!",
            "filesink", f"location={mp4_path}",
        ]
        subprocess.run(gst_cmd, check=True)
        print(f"Wrote MP4: {mp4_path} ({mp4_path.stat().st_size / 1e6:.2f} MB)")

        # Compact animated README GIF (960x540, 2s/frame holds nicely for reading)
        gif_frames[0].save(
            gif_path,
            save_all=True,
            append_images=gif_frames[1:],
            duration=1100,
            loop=0,
            optimize=True,
        )
        print(f"Wrote GIF: {gif_path} ({gif_path.stat().st_size / 1e6:.2f} MB, {len(gif_frames)} frames)")
    finally:
        shutil.rmtree(tmp_dir, ignore_errors=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
