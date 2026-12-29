"""HML v1 T0 UDP & plain raw UDP benchmark server for ESP8266 MicroPython.

Listens on UDP port 55102 for hole-punched trigger commands from a host:
  PING                                   -> replies b"PONG:<mem_free>"
  SENSOR:<frames>:<sleep_ms>:<delay_ms>  -> 256 x float32 (1024 B) HML v1 sine+anomaly
  HML:<frames>:<size>:<sleep_ms>:<delay> -> multi-fragment HML v1 stress stream
  RAW:<frames>:<size>:<sleep_ms>:<delay> -> plain raw UDP baseline (8B hdr, no CRC)

Uses preallocated reusable TX buffers to avoid heap fragmentation on ESP8266.
"""

import gc
import math
import socket
import struct
import time

import hml_crc_viper as hcrc

MAGIC = b"HML1"
VERSION = 1
FLAG_START = 0x01
FLAG_END = 0x02
MAX_FRAG = 1428
STREAM_ID = 1
TRIGGER_PORT = 55102

_TX_BUF = bytearray(1460)
_TX_MV = memoryview(_TX_BUF)
_TPL = bytearray((j * 73 + 19) & 0xFF for j in range(MAX_FRAG))
gc.collect()


def _send_retry(sock, view, dest, max_tries=10):
    tries = 0
    while True:
        try:
            sock.sendto(view, dest)
            return tries, 0
        except OSError:
            tries += 1
            if tries >= max_tries:
                return tries, 1
            time.sleep_ms(1)


def _send_hml_frag(sock, dest, seq, frag_idx, frag_cnt, flags, ts_us, clen):
    struct.pack_into(
        ">4sBBHIHHQH", _TX_BUF, 0,
        MAGIC, VERSION, flags, STREAM_ID, seq & 0xFFFFFFFF,
        frag_idx, frag_cnt, ts_us, clen
    )
    hc = hcrc.crc16_viper(_TX_BUF, 0, 26)
    _TX_BUF[26] = (hc >> 8) & 0xFF
    _TX_BUF[27] = hc & 0xFF
    pc = hcrc.crc16_viper(_TX_BUF, 28, clen)
    end = 28 + clen
    _TX_BUF[end] = (pc >> 8) & 0xFF
    _TX_BUF[end + 1] = pc & 0xFF
    return _send_retry(sock, _TX_MV[:end + 2], dest)


def _make_sensor_bufs():
    n = 256
    norm = bytearray(n * 4)
    anom = bytearray(n * 4)
    two_pi = 2.0 * math.pi
    for i in range(n):
        v = math.sin(two_pi * 3.0 * i / n)
        struct.pack_into("<f", norm, i * 4, v)
        if 85 <= i < 128:
            v += 2.5 * math.sin(two_pi * 25.0 * i / n)
        struct.pack_into("<f", anom, i * 4, v)
    return norm, anom


def _run_sensor(sock, dest, total_frames, sleep_ms, delay_ms):
    norm, anom = _make_sensor_bufs()
    time.sleep_ms(delay_ms)
    gc.collect()
    t0 = time.ticks_ms()
    retries = 0
    errs = 0
    for f in range(total_frames):
        src = anom if (f % 10) == 9 else norm
        _TX_MV[28:28 + 1024] = src
        ts_us = time.ticks_us() & 0x7FFFFFFF
        r, e = _send_hml_frag(sock, dest, f, 0, 1, FLAG_START | FLAG_END, ts_us, 1024)
        retries += r
        errs += e
        if sleep_ms > 0:
            time.sleep_ms(sleep_ms)
    ms = max(1, time.ticks_diff(time.ticks_ms(), t0))
    nbytes = total_frames * 1024
    kbs = (nbytes / 1024.0) / (ms / 1000.0)
    print("SENSOR_DONE frames=%d bytes=%d ms=%d goodput_kbs=%.2f retries=%d err=%d mem=%d" %
          (total_frames, nbytes, ms, kbs, retries, errs, gc.mem_free()))


def _run_bulk(sock, dest, mode, total_frames, frame_size, sleep_ms, delay_ms):
    frag_cnt = (frame_size + MAX_FRAG - 1) // MAX_FRAG
    time.sleep_ms(delay_ms)
    gc.collect()
    t0 = time.ticks_ms()
    seq = 0
    dgrams = 0
    total_bytes = 0
    retries = 0
    errs = 0
    is_hml = (mode == "HML")
    off_pay = 28 if is_hml else 0

    for f in range(total_frames):
        rem = frame_size
        frag_idx = 0
        while rem > 0:
            clen = MAX_FRAG if rem > MAX_FRAG else rem
            _TX_MV[off_pay:off_pay + clen] = memoryview(_TPL)[:clen]
            if clen >= 8:
                struct.pack_into(">II", _TX_BUF, off_pay, f, frag_idx)
            if is_hml:
                flags = 0
                if frag_idx == 0:
                    flags |= FLAG_START
                if rem <= MAX_FRAG:
                    flags |= FLAG_END
                ts_us = time.ticks_us() & 0x7FFFFFFF
                r, e = _send_hml_frag(sock, dest, seq, frag_idx, frag_cnt, flags, ts_us, clen)
            else:
                r, e = _send_retry(sock, _TX_MV[:clen], dest)
            retries += r
            errs += e
            seq += 1
            frag_idx += 1
            rem -= clen
            dgrams += 1
            total_bytes += clen
        if sleep_ms > 0:
            time.sleep_ms(sleep_ms)

    ms = max(1, time.ticks_diff(time.ticks_ms(), t0))
    kbs = (total_bytes / 1024.0) / (ms / 1000.0)
    print("%s_DONE frames=%d dgrams=%d bytes=%d ms=%d goodput_kbs=%.2f retries=%d err=%d mem=%d" %
          (mode, total_frames, dgrams, total_bytes, ms, kbs, retries, errs, gc.mem_free()))


def run():
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind(("0.0.0.0", TRIGGER_PORT))
    print("BENCH_READY port=%d mem=%d" % (TRIGGER_PORT, gc.mem_free()))
    while True:
        msg, dest = sock.recvfrom(128)
        parts = msg.decode().strip().split(":")
        cmd = parts[0]
        if cmd == "PING":
            sock.sendto(("PONG:%d" % gc.mem_free()).encode(), dest)
        elif cmd == "SENSOR":
            n = int(parts[1]) if len(parts) > 1 else 20
            sl = int(parts[2]) if len(parts) > 2 else 10
            dl = int(parts[3]) if len(parts) > 3 else 1500
            _run_sensor(sock, dest, n, sl, dl)
        elif cmd == "HML" or cmd == "RAW":
            n = int(parts[1]) if len(parts) > 1 else 50
            sz = int(parts[2]) if len(parts) > 2 else 4096
            sl = int(parts[3]) if len(parts) > 3 else 5
            dl = int(parts[4]) if len(parts) > 4 else 1500
            _run_bulk(sock, dest, cmd, n, sz, sl, dl)
        elif cmd == "STOP":
            print("BENCH_STOP")
            sock.close()
            return
