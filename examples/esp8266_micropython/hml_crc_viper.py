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
import machine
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


def _build_crc32_nib():
    tbl = array("I", [0] * 16)
    for i in range(16):
        c = i
        for _ in range(4):
            if c & 1:
                c = (c >> 1) ^ 0xEDB88320
            else:
                c >>= 1
        tbl[i] = c
    return tbl


_CRC_TABLE = _build_table()
_CRC32_NIB = _build_crc32_nib()
_CRC32_STATE = array("I", [0])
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


@micropython.viper
def _crc32_nib_viper(buf, off: int, n: int, tbl_obj, st_obj):
    p = ptr8(buf)
    t = ptr32(tbl_obj)
    st = ptr32(st_obj)
    crc: int = st[0]
    end: int = off + n
    i: int = off
    while i < end:
        crc ^= p[i]
        crc = ((crc >> 4) & 0x0FFFFFFF) ^ t[crc & 0xF]
        crc = ((crc >> 4) & 0x0FFFFFFF) ^ t[crc & 0xF]
        i += 1
    st[0] = crc


def crc16_viper(buf, off=0, n=None):
    if n is None:
        n = len(buf) - off
    return _crc16_tbl_viper(buf, off, n, _CRC_TABLE)


def crc32_update(state, buf, off=0, n=None):
    if n is None:
        n = len(buf) - off
    _CRC32_STATE[0] = state & 0xFFFFFFFF
    _crc32_nib_viper(buf, off, n, _CRC32_NIB, _CRC32_STATE)
    return _CRC32_STATE[0]


def crc32_ieee(buf, off=0, n=None):
    return (crc32_update(0xFFFFFFFF, buf, off, n) ^ 0xFFFFFFFF) & 0xFFFFFFFF


def crc32_py(buf, off=0, n=None):
    if n is None:
        n = len(buf) - off
    crc = 0xFFFFFFFF
    end = off + n
    for i in range(off, end):
        crc ^= buf[i]
        for _ in range(8):
            if crc & 1:
                crc = (crc >> 1) ^ 0xEDB88320
            else:
                crc >>= 1
    return (crc ^ 0xFFFFFFFF) & 0xFFFFFFFF


def self_test():
    golden = crc16_viper(b"123456789", 0, 9)
    py_golden = crc16_py(b"123456789", 0, 9)
    assert golden == 0x29B1 and py_golden == 0x29B1, "CRC16 mismatch"
    c32_golden = crc32_ieee(b"123456789", 0, 9)
    assert c32_golden == 0xCBF43926, "CRC32 mismatch: 0x%08x" % c32_golden
    icrc_seed = crc32_update(0xFFFFFFFF, b"\xff" * 8, 0, 8)
    assert icrc_seed == 0xDEBB20E3, "ICRC seed mismatch: 0x%08x" % icrc_seed
    mhz = machine.freq() // 1000000
    print("CRC_GOLDEN: freq_mhz=%d crc16=0x%04x crc32=0x%08x icrc_seed=0x%08x mode=table esp_free=%d gc_free=%d" %
          (mhz, golden, c32_golden, icrc_seed, esp.freemem(), gc.mem_free()))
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
        print("CRC_BENCH freq_mhz=%d sz=%d py_us=%d viper_us=%d speedup=%.1fx crc=0x%04x" %
              (mhz, sz, dt_p, dt_v, spd, vp))
        if sz == 1024:
            t0 = time.ticks_us()
            c32v = crc32_ieee(buf, 0, sz)
            dt_32v = time.ticks_diff(time.ticks_us(), t0)
            t0 = time.ticks_us()
            c32p = crc32_py(buf, 0, sz)
            dt_32p = time.ticks_diff(time.ticks_us(), t0)
            assert c32v == c32p, "CRC32 py vs viper mismatch"
            spd32 = (dt_32p / dt_32v) if dt_32v > 0 else 0.0
            print("CRC32_BENCH freq_mhz=%d sz=%d py_us=%d viper_us=%d speedup=%.1fx crc=0x%08x" %
                  (mhz, sz, dt_32p, dt_32v, spd32, c32v))
        buf = None
        gc.collect()
