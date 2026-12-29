"""HML v1 T0 UDP & plain raw UDP benchmark server for ESP8266 MicroPython.

Listens on UDP port 55102 for hole-punched trigger commands from a host:
  PING                                                        -> replies b"PONG:<mem_free>"
  FREQ:<80|160>                                               -> sets CPU freq & replies b"FREQ_OK:<mhz>"
  SENSOR:<frames>:<sleep_ms>:<delay_ms>                       -> 256 x float32 (1024 B) HML v1 sine+anomaly
  HML:<frames>:<size>:<sleep_ms>:<delay>[:<frag_sleep_ms>]    -> multi-fragment HML v1 stress stream
  RAW:<frames>:<size>:<sleep_ms>:<delay>[:<frag_sleep_ms>]    -> plain raw UDP baseline (8B hdr, no CRC)
  ROCE:<frames>:<size>:<pmtu>:<sleep_ms>:<delay>[:<frag_sl>]  -> T1a IBTA Annex A17 RoCEv2

Uses preallocated reusable TX buffers to avoid heap fragmentation on ESP8266.
"""

import esp
import gc
import machine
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
_PSHDR = bytearray(40)
_PSHDR_MV = memoryview(_PSHDR)
_TPL = bytearray((j * 73 + 19) & 0xFF for j in range(MAX_FRAG))
gc.collect()

ROCE_PORT = 14791
ROCE_WIN_BASE = 0x100000
ROCE_RKEY = 0xDEADBEEF
ROCE_DEST_QP = 0x001234
ROCE_PSN_START = 0x001000
ROCE_OP_UC_WRITE = 0x2A
ROCE_OP_UC_WRITE_IMM = 0x2B
ROCE_ICRC_SEED = 0xDEBB20E3
ROCE_SRC_IP = b"\xc0\xa8\x64\x8a"  # 192.168.100.138
ROCE_DST_IP = b"\x0a\x00\x02\x0f"  # 10.0.2.15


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


def _run_bulk(sock, dest, mode, total_frames, frame_size, sleep_ms, delay_ms, frag_sleep_ms=0):
    frag_cnt = (frame_size + MAX_FRAG - 1) // MAX_FRAG
    if delay_ms > 0:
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
            if frag_sleep_ms > 0 and (rem > 0 or sleep_ms == 0):
                time.sleep_ms(frag_sleep_ms)
        if sleep_ms > 0:
            time.sleep_ms(sleep_ms)

    ms = max(1, time.ticks_diff(time.ticks_ms(), t0))
    kbs = (total_bytes / 1024.0) / (ms / 1000.0)
    print("%s_DONE frames=%d dgrams=%d bytes=%d ms=%d goodput_kbs=%.2f retries=%d err=%d esp_free=%d mem=%d" %
          (mode, total_frames, dgrams, total_bytes, ms, kbs, retries, errs, esp.freemem(), gc.mem_free()))


def send_hml_direct(ip, port, total_frames, frame_size, sleep_ms=10, frag_sleep_ms=0):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        _run_bulk(sock, (ip, port), "HML", total_frames, frame_size, sleep_ms, 0, frag_sleep_ms)
    finally:
        sock.close()


def _send_roce_pkt(sock, dest, op, psn, va, clen, imm=None):
    pad = (4 - (clen & 3)) & 3
    imm_len = 4 if imm is not None else 0
    cov = 12 + 16 + imm_len + clen + pad
    ulen = 8 + cov + 4
    tot_len = 20 + ulen
    # IPv4 (20 B) + UDP (8 B) + BTH (12 B) = 40 B
    struct.pack_into(
        ">BBHHHBBH4s4sHHHHBBHBBBBBBBB", _TX_BUF, 0,
        0x45, 0, tot_len, 0, 0x4000, 64, 17, 0, ROCE_SRC_IP, ROCE_DST_IP,
        TRIGGER_PORT, ROCE_PORT, ulen, 0,
        op, pad << 4, 0xFFFF,
        0, (ROCE_DEST_QP >> 16) & 0xFF, (ROCE_DEST_QP >> 8) & 0xFF, ROCE_DEST_QP & 0xFF,
        0, (psn >> 16) & 0xFF, (psn >> 8) & 0xFF, psn & 0xFF
    )
    # RETH (16 B) at offset 40..56
    struct.pack_into(">QII", _TX_BUF, 40, va, ROCE_RKEY, clen)
    pay_off = 56
    if imm is not None:
        struct.pack_into(">I", _TX_BUF, 56, imm & 0xFFFFFFFF)
        pay_off = 60
    end_pay = pay_off + clen
    for i in range(pad):
        _TX_BUF[end_pay + i] = 0
    # IBTA Annex A17 masked IPv4/UDP/BTH prefix (40 B)
    _PSHDR_MV[0:40] = _TX_MV[0:40]
    _PSHDR[1] = 0xFF
    _PSHDR[8] = 0xFF
    _PSHDR[10] = 0xFF
    _PSHDR[11] = 0xFF
    _PSHDR[26] = 0xFF
    _PSHDR[27] = 0xFF
    _PSHDR[32] = 0xFF
    c = hcrc.crc32_update(ROCE_ICRC_SEED, _PSHDR, 0, 40)
    c = hcrc.crc32_update(c, _TX_BUF, 40, cov - 12)
    icrc = (c ^ 0xFFFFFFFF) & 0xFFFFFFFF
    struct.pack_into("<I", _TX_BUF, end_pay + pad, icrc)
    return _send_retry(sock, _TX_MV[:tot_len], dest)


def _run_roce(sock, dest, total_frames, frame_size, pmtu, sleep_ms, delay_ms, frag_sleep_ms=0):
    if delay_ms > 0:
        time.sleep_ms(delay_ms)
    gc.collect()
    t0 = time.ticks_ms()
    psn = ROCE_PSN_START
    pkts = 0
    total_bytes = 0
    retries = 0
    errs = 0
    for f in range(total_frames):
        rem = frame_size
        off = 0
        pidx = 0
        crc_st = 0xFFFFFFFF
        while rem > 0:
            clen = pmtu if rem > pmtu else rem
            _TX_MV[56:56 + clen] = memoryview(_TPL)[:clen]
            if clen >= 8:
                struct.pack_into(">II", _TX_BUF, 56, f, pidx)
            crc_st = hcrc.crc32_update(crc_st, _TX_BUF, 56, clen)
            r, e = _send_roce_pkt(sock, dest, ROCE_OP_UC_WRITE, psn, ROCE_WIN_BASE + off, clen, None)
            retries += r
            errs += e
            psn = (psn + 1) & 0xFFFFFF
            off += clen
            rem -= clen
            pidx += 1
            pkts += 1
            total_bytes += clen
            if frag_sleep_ms > 0:
                time.sleep_ms(frag_sleep_ms)
        # 20-byte EOF metadata write (UC RDMA WRITE_WITH_IMM, op=0x2B)
        fcrc = (crc_st ^ 0xFFFFFFFF) & 0xFFFFFFFF
        struct.pack_into("<IHHIII", _TX_BUF, 60, 0x484D4C31, 1, 0, f, frame_size, fcrc)
        r, e = _send_roce_pkt(sock, dest, ROCE_OP_UC_WRITE_IMM, psn, ROCE_WIN_BASE + frame_size, 20, f)
        retries += r
        errs += e
        psn = (psn + 1) & 0xFFFFFF
        pkts += 1
        if frag_sleep_ms > 0 and sleep_ms == 0:
            time.sleep_ms(frag_sleep_ms)
        if sleep_ms > 0:
            time.sleep_ms(sleep_ms)
    ms = max(1, time.ticks_diff(time.ticks_ms(), t0))
    kbs = (total_bytes / 1024.0) / (ms / 1000.0)
    print("ROCE_DONE frames=%d pkts=%d bytes=%d ms=%d goodput_kbs=%.2f retries=%d err=%d esp_free=%d mem=%d" %
          (total_frames, pkts, total_bytes, ms, kbs, retries, errs, esp.freemem(), gc.mem_free()))


def run():
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind(("0.0.0.0", TRIGGER_PORT))
    print("BENCH_READY port=%d freq_mhz=%d esp_free=%d mem=%d" %
          (TRIGGER_PORT, machine.freq() // 1000000, esp.freemem(), gc.mem_free()))
    while True:
        msg, dest = sock.recvfrom(128)
        parts = msg.decode().strip().split(":")
        cmd = parts[0]
        if cmd == "PING":
            sock.sendto(("PONG:%d:%d" % (machine.freq() // 1000000, gc.mem_free())).encode(), dest)
        elif cmd == "FREQ":
            mhz = int(parts[1]) if len(parts) > 1 else 160
            if mhz in (80, 160):
                machine.freq(mhz * 1000000)
            sock.sendto(("FREQ_OK:%d" % (machine.freq() // 1000000)).encode(), dest)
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
            fsl = int(parts[5]) if len(parts) > 5 else 0
            if cmd == "HML":
                print("DEST %s %d" % (dest[0], dest[1]))
            _run_bulk(sock, dest, cmd, n, sz, sl, dl, fsl)
        elif cmd == "ROCE":
            n = int(parts[1]) if len(parts) > 1 else 20
            sz = int(parts[2]) if len(parts) > 2 else 2501
            pmtu = int(parts[3]) if len(parts) > 3 else 1024
            sl = int(parts[4]) if len(parts) > 4 else 20
            dl = int(parts[5]) if len(parts) > 5 else 1500
            fsl = int(parts[6]) if len(parts) > 6 else 0
            _run_roce(sock, dest, n, sz, pmtu, sl, dl, fsl)
        elif cmd == "STOP":
            print("BENCH_STOP")
            sock.close()
            return
