"""CRC-16/CCITT (poly 0x1021, init 0xFFFF, no final XOR) for ESP8266 MicroPython.

Provides a pure-Python reference implementation and a compact table-driven
@micropython.viper native implementation.

IMPORTANT (ESP8266 C heap):
ESP8266EX running MicroPython v1.29.0 has only ~8.7 KB of free SDK C heap
(esp.freemem()) shared with lwIP TX pbufs. Allocating 8 KB via esp.malloc()
starves lwIP and triggers ENOMEM on UDP datagrams >= 256 B. Keep the native
code buffer small (2 KB) so full 1458-byte MTU datagrams send cleanly.
"""

from array import array
import esp
import gc
import micropython
import time

try:
    _NATIVE_BUF = esp.malloc(2048)
    if _NATIVE_BUF:
        esp.set_native_code_location(_NATIVE_BUF, 2048)
except Exception:
    pass


def _build_table():
    tbl = array("H", [0] * 256)
    for i in range(256):
        c = i << 8
        for _ in range(8):
            if c & 0x8000:
                c = ((c << 1) ^ 0x1021) & 0xFFFF
            else:
                c = (c << 1) & 0xFFFF
        tbl[i] = c
    return tbl


_CRC_TABLE = _build_table()
gc.collect()


def crc16_py(buf, off=0, n=None):
    if n is None:
        n = len(buf) - off
    crc = 0xFFFF
    end = off + n
    for i in range(off, end):
        crc ^= buf[i] << 8
        for _ in range(8):
            if crc & 0x8000:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF
    return crc


@micropython.viper
def _crc16_tbl_viper(buf, off: int, n: int, tbl_obj) -> int:
    p = ptr8(buf)
    t = ptr16(tbl_obj)
    crc: int = 0xFFFF
    end: int = off + n
    i: int = off
    while i < end:
        idx: int = ((crc >> 8) ^ p[i]) & 0xFF
        crc = ((crc << 8) & 0xFFFF) ^ t[idx]
        i += 1
    return crc


def crc16_viper(buf, off=0, n=None):
    if n is None:
        n = len(buf) - off
    return _crc16_tbl_viper(buf, off, n, _CRC_TABLE)


def self_test():
    golden = crc16_viper(b"123456789", 0, 9)
    py_golden = crc16_py(b"123456789", 0, 9)
    assert golden == 0x29B1 and py_golden == 0x29B1, "CRC mismatch"
    print("CRC_GOLDEN: 0x%04x mode=table esp_free=%d gc_free=%d" %
          (golden, esp.freemem(), gc.mem_free()))
    for sz in (1024, 1428):
        buf = bytearray((i * 73 + 19) & 0xFF for i in range(sz))
        t0 = time.ticks_us()
        vp = crc16_viper(buf, 0, sz)
        dt_v = time.ticks_diff(time.ticks_us(), t0)
        t0 = time.ticks_us()
        pp = crc16_py(buf, 0, sz)
        dt_p = time.ticks_diff(time.ticks_us(), t0)
        assert vp == pp, "CRC py vs viper mismatch"
        spd = (dt_p / dt_v) if dt_v > 0 else 0.0
        print("CRC_BENCH sz=%d py_us=%d viper_us=%d speedup=%.1fx crc=0x%04x" %
              (sz, dt_p, dt_v, spd, vp))
        buf = None
        gc.collect()
