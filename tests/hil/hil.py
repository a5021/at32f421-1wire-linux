#!/usr/bin/env python3
"""Armbian hardware-in-the-loop tests for the AT32F421 1-Wire bridge.

Runs on the target (ROCK 3A).  No RP2040 is used.  The suite covers:

  direct   - /dev/i2c-N register-map conformance with the kernel driver unbound
  driver   - sysfs + /dev/at32f421_raw (DS2431 windows, DS2413, reset)
  fuse     - /run/1wire files, cache behaviour, read-only EEPROM, concurrency
  fault    - REG_FAULT injection and recovery (driver unbound)
  soak     - mixed long-running load with latency/error/RSS statistics

The direct/fault modes stop 1wirefs and unbind the i2c client; the finally
block always restores both.

Usage:
    ./hil.py all --json /tmp/hil.json
    ./hil.py direct driver fuse
    ./hil.py soak --minutes 20 --json /tmp/soak.json

The logic analyzer is driven from the host by la_capture.py; it is not needed
for the functional suite.
"""

import argparse
import ctypes
import errno
import fcntl
import glob
import json
import os
import random
import re
import statistics
import subprocess
import sys
import threading
import time

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
I2C_BUS = int(os.environ.get("HIL_I2C_BUS", "3"))
I2C_ADDR = int(os.environ.get("HIL_I2C_ADDR", "0x42"), 0)
RAW_DEV = os.environ.get("HIL_RAW", "/dev/at32f421_raw")
FUSE_ROOT = os.environ.get("HIL_FUSE", "/run/1wire")
SYSFS = "/sys/bus/i2c/devices/%d-%04x" % (I2C_BUS, I2C_ADDR)
DRIVER = "/sys/bus/i2c/drivers/at32f421_w1"
CLIENT = "%d-%04x" % (I2C_BUS, I2C_ADDR)


# ---------------------------------------------------------------- constants

def load_defines(path):
    out = {}
    with open(path, "r", encoding="utf-8") as fh:
        for line in fh:
            m = re.match(r"^\s*#\s*define\s+([A-Z][A-Z0-9_]*)\s+"
                         r"(0x[0-9A-Fa-f]+|[0-9]+)[uUlL]*\b", line)
            if m:
                out[m.group(1)] = int(m.group(2), 0)
    return out


D = load_defines(os.path.join(REPO, "protocol", "at32f421_regs.h"))


def reg(name):
    return D[name]


# ---------------------------------------------------------------- i2c raw

I2C_RDWR = 0x0707
I2C_M_RD = 0x0001

_libc = ctypes.CDLL("libc.so.6", use_errno=True)
_libc.ioctl.argtypes = [ctypes.c_int, ctypes.c_ulong, ctypes.c_void_p]
_libc.ioctl.restype = ctypes.c_int


def do_ioctl(fd, request, arg):
    """Python's fcntl.ioctl rejects _IOWR values above INT_MAX on this build."""
    ctypes.set_errno(0)
    ret = _libc.ioctl(fd, ctypes.c_ulong(request), ctypes.c_void_p(arg))
    if ret < 0:
        err = ctypes.get_errno()
        raise OSError(err, os.strerror(err))
    return ret


def ioctl_errno(fd, request, arg):
    """Return the errno of an ioctl that is expected to fail, or 0."""
    try:
        do_ioctl(fd, request, arg)
    except OSError as exc:
        return exc.errno
    return 0


class i2c_msg(ctypes.Structure):
    _fields_ = [("addr", ctypes.c_uint16),
                ("flags", ctypes.c_uint16),
                ("len", ctypes.c_uint16),
                ("buf", ctypes.POINTER(ctypes.c_uint8))]


class i2c_rdwr_ioctl_data(ctypes.Structure):
    _fields_ = [("msgs", ctypes.POINTER(i2c_msg)),
                ("nmsgs", ctypes.c_uint32)]


class I2C:
    def __init__(self, bus=I2C_BUS, addr=I2C_ADDR):
        self.addr = addr
        self.fd = os.open("/dev/i2c-%d" % bus, os.O_RDWR)

    def close(self):
        if self.fd >= 0:
            os.close(self.fd)
            self.fd = -1

    def _transfer(self, msgs):
        arr = (i2c_msg * len(msgs))()
        keep = []
        for i, (flags, data) in enumerate(msgs):
            buf = (ctypes.c_uint8 * len(data)).from_buffer_copy(data)
            keep.append(buf)
            arr[i] = i2c_msg(self.addr, flags, len(data), buf)
        data = i2c_rdwr_ioctl_data(ctypes.cast(arr, ctypes.POINTER(i2c_msg)),
                                   len(msgs))
        do_ioctl(self.fd, I2C_RDWR, ctypes.addressof(data))
        return [bytes(b) for b in keep]

    def write(self, data):
        self._transfer([(0, bytes(data))])

    def read_reg(self, regaddr, length):
        # Use two ordinary transfers instead of one combined write/read.
        # The Rockchip RK3x driver's combined mode corrupts the last bits at
        # high speed; the bridge keeps its register pointer across the STOP,
        # so the split form is reliable (and is what at32f421_w1.ko uses).
        self.write(bytes([regaddr]))
        return self._transfer([(I2C_M_RD, bytes(length))])[0]

    def read_map(self, chunk=32):
        """Read the 256-byte map in chunks (the driver uses 32-byte frames)."""
        out = bytearray()
        for off in range(0, 256, chunk):
            out += self.read_reg(off, min(chunk, 256 - off))
        return bytes(out)

    def read_map_bulk(self):
        return self.read_reg(0, 256)

    def write_reg(self, regaddr, values):
        self.write(bytes([regaddr]) + bytes(values))


def crc16_ccitt(data):
    crc = 0xFFFF
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def map_crc_skip(i):
    return (i == reg("REG_FLAGS") or i == reg("REG_SEQ") or
            i == reg("REG_BANK") or
            0x09 <= i <= 0x0F or 0x60 <= i <= 0x6F or
            0x49 <= i <= 0x4A or 0x4C <= i <= 0x4D or
            0x4E <= i <= 0x4F or 0x50 <= i <= 0x52 or
            0x5C <= i <= 0x5F or 0x53 <= i <= 0x5B or
            0x79 <= i <= 0x7F)


def map_crc(data):
    crc = 0xFFFF
    for i, b in enumerate(data[:256]):
        if map_crc_skip(i):
            continue
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def crc8_dallas(data):
    crc = 0
    for b in data:
        for _ in range(8):
            mix = (crc ^ b) & 1
            crc >>= 1
            if mix:
                crc ^= 0x8C
            b >>= 1
    return crc


def read_map_valid(i2c, retries=6):
    """The map is a pointer swap, but a 256-byte read spans several frames and
    can straddle a publish.  Retry, exactly like the kernel driver."""
    why = "no snapshot"
    for _ in range(retries):
        m = i2c.read_map()
        ok, why = map_valid(m)
        if ok:
            return m, ""
        time.sleep(0.01)
    return None, why


def map_valid(data):
    if len(data) < 256:
        return False, "short map"
    if data[reg("REG_MAGIC")] != D["REG_MAGIC_VALUE"]:
        return False, "magic 0x%02x" % data[reg("REG_MAGIC")]
    if not (data[reg("REG_FLAGS")] & D["FLAG_SNAPSHOT"]):
        return False, "snapshot flag clear"
    stored = data[reg("REG_MAP_CRC_L")] | (data[reg("REG_MAP_CRC_H")] << 8)
    want = map_crc(data)
    if stored != want:
        return False, "map crc %04x != %04x" % (stored, want)
    n = min(data[reg("REG_DEVICES")], 16)
    for i in range(n):
        rom = data[reg("REG_ROMS") + 8 * i: reg("REG_ROMS") + 8 * i + 8]
        if crc8_dallas(rom[:7]) != rom[7]:
            return False, "rom %d crc" % i
    return True, ""


# ---------------------------------------------------------------- execution

class Suite:
    def __init__(self, name):
        self.name = name
        self.results = []

    def check(self, tid, name, ok, detail="", ms=None):
        self.results.append({"id": tid, "name": name, "ok": bool(ok),
                             "detail": detail, "ms": ms})
        print("%-6s %-34s %s%s" % (tid, name, "PASS" if ok else "FAIL",
                                   (" - " + detail) if detail else ""))
        return ok

    def run(self, tid, name, fn):
        t0 = time.monotonic()
        try:
            ok, detail = fn()
        except Exception as exc:  # noqa: BLE001 - report every failure
            ok, detail = False, "%s: %s" % (type(exc).__name__, exc)
        return self.check(tid, name, ok, detail, int((time.monotonic() - t0) * 1000))


def sh(cmd, timeout=30, check=False):
    try:
        p = subprocess.run(cmd, shell=isinstance(cmd, str), timeout=timeout,
                           text=True, capture_output=True)
        if check and p.returncode != 0:
            raise RuntimeError("%s: %s" % (cmd, p.stderr.strip()))
        return p
    except subprocess.TimeoutExpired:
        return None


def wait_file(path, timeout=10):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if os.path.exists(path):
            return True
        time.sleep(0.1)
    return False


def stop_fuse():
    sh(["systemctl", "stop", "1wirefs.service"], timeout=30)


def start_fuse():
    sh(["systemctl", "start", "1wirefs.service"], timeout=30)
    for _ in range(50):
        if os.path.isdir(os.path.join(FUSE_ROOT, "bridge")):
            return True
        time.sleep(0.1)
    return False


def unbind_driver():
    if os.path.exists(os.path.join(DRIVER, CLIENT)):
        with open(os.path.join(DRIVER, "unbind"), "w") as fh:
            fh.write(CLIENT)
    for _ in range(50):
        if not os.path.exists(os.path.join(DRIVER, CLIENT)):
            return True
        time.sleep(0.05)
    return False


def bind_driver():
    """Bind the client, recreating it if a marginal 400 kHz probe failed.

    At 400 kHz the 256-byte probe read can fail with -ENODEV/-EAGAIN.  The
    driver then leaves the client unbound; delete/recreate it and retry.
    """
    new_dev = "/sys/bus/i2c/devices/i2c-%d/new_device" % I2C_BUS
    del_dev = "/sys/bus/i2c/devices/i2c-%d/delete_device" % I2C_BUS
    for attempt in range(6):
        if os.path.exists(os.path.join(SYSFS, "version")):
            return True
        if not os.path.exists(SYSFS):
            try:
                with open(new_dev, "w") as fh:
                    fh.write("at32f421_w1 0x%02x" % I2C_ADDR)
            except OSError:
                pass
        elif not os.path.exists(os.path.join(DRIVER, CLIENT)):
            try:
                with open(os.path.join(DRIVER, "bind"), "w") as fh:
                    fh.write(CLIENT)
            except OSError:
                pass
        for _ in range(20):
            if os.path.exists(os.path.join(SYSFS, "version")):
                return True
            time.sleep(0.1)
        # Probe failed: recreate the client so the next attempt is clean.
        try:
            if os.path.exists(SYSFS):
                with open(del_dev, "w") as fh:
                    fh.write("0x%02x" % I2C_ADDR)
        except OSError:
            pass
        time.sleep(0.3)
    return False


# ---------------------------------------------------------------- direct

def suite_direct(s):
    i2c = I2C()
    try:
        t0 = time.monotonic()
        magic = i2c.read_reg(0x00, 1)[0]
        s.check("D01", "probe/magic", magic == D["REG_MAGIC_VALUE"],
                "0x%02x" % magic,
                int((time.monotonic() - t0) * 1000))
        base_speed = i2c.read_reg(reg("REG_SPEED"), 1)[0]
        t0 = time.monotonic()
        ver = i2c.read_reg(reg("REG_VERSION"), 1)[0]
        s.check("D02", "version", ver == D["AT32_MAP_VERSION"], "%d" % ver,
                int((time.monotonic() - t0) * 1000))

        def d03():
            m, why = read_map_valid(i2c)
            return m is not None, why
        s.run("D03", "map 256 + crc + rom crc", d03)

        def d04():
            m, why = read_map_valid(i2c)
            if m is None:
                return False, why
            # pointer increments: read a 4-byte window at 0x10
            got = i2c.read_reg(reg("REG_TEMP"), 4)
            want = m[reg("REG_TEMP"):reg("REG_TEMP") + 4]
            return got == want, "%s vs %s" % (got.hex(), want.hex())
        s.run("D04", "pointer increment", d04)

        def d05():
            m, why = read_map_valid(i2c)
            if m is None:
                return False, why
            # read two bytes from the last address; the bridge wraps to 0
            got = i2c.read_reg(0xFF, 2)
            ok = got[0] == m[0xFF] and got[1] in (m[0x00], 0xFF)
            return ok, got.hex()
        s.run("D05", "pointer wrap", d05)

        def d06():
            before = i2c.read_reg(reg("REG_VERSION"), 1)[0]
            i2c.write_reg(reg("REG_VERSION"), [0xAA])
            time.sleep(0.3)
            after = i2c.read_reg(reg("REG_VERSION"), 1)[0]
            return after == before, "before=%d after=%d" % (before, after)
        s.run("D06", "read-only write ignored", d06)

        def d07():
            i2c.write_reg(reg("REG_SPEED"), [2])
            speed = i2c.read_reg(reg("REG_SPEED"), 1)[0]
            i2c.write_reg(reg("REG_SPEED"), [base_speed])
            return speed in (0, 1), "speed=%d" % speed
        s.run("D07", "invalid speed rejected", d07)

        def d08():
            i2c.write_reg(reg("REG_CMD"), [0x55])
            time.sleep(0.5)
            m, why = read_map_valid(i2c)
            return m is not None, why
        s.run("D08", "unknown command survival", d08)

        def d09():
            i2c.write_reg(reg("REG_CMD"), [D["CMD_RESCAN"]])
            time.sleep(0.05)
            i2c.write_reg(reg("REG_CMD"), [D["CMD_CLEAR_COUNTERS"]])
            time.sleep(3.0)
            m, why = read_map_valid(i2c)
            return m is not None, why
        s.run("D09", "command while busy", d09)

        def d10():
            seen = 0
            for _ in range(64):
                m, why = read_map_valid(i2c)
                if m is None:
                    return False, why
                if m[reg("REG_SEQ")] & 1:
                    return False, "odd seq %d" % m[reg("REG_SEQ")]
                seen += 1
                time.sleep(0.05)
            return True, "%d snapshots" % seen
        s.run("D10", "torn snapshot check", d10)

        def d11():
            a = i2c.read_reg(reg("REG_CYCLE_L"), 2)
            time.sleep(3.5)
            b = i2c.read_reg(reg("REG_CYCLE_L"), 2)
            ca = a[0] | (a[1] << 8)
            cb = b[0] | (b[1] << 8)
            return ((cb - ca) & 0xFFFF) > 0, "%d -> %d" % (ca, cb)
        s.run("D11", "cycle advances", d11)

        def d12():
            m, why = read_map_valid(i2c)
            if m is None:
                return False, why
            health = m[reg("REG_HEALTH")]
            err = m[reg("REG_ERR_BUS")]
            return True, "health=0x%02x err_bus=%d" % (health, err)
        s.run("D12", "health readable", d12)

        def d13():
            try:
                i2c.write_reg(reg("REG_SPEED"), [1])
                time.sleep(0.3)
                speed = i2c.read_reg(reg("REG_SPEED"), 1)[0]
                m, why = read_map_valid(i2c)
            finally:
                i2c.write_reg(reg("REG_SPEED"), [base_speed])
                time.sleep(0.2)
            return speed == 1 and m is not None, \
                "speed=%d %s" % (speed, why if m is None else "map ok")
        s.run("D13", "speed=400 register path", d13)
    finally:
        i2c.close()


# ---------------------------------------------------------------- driver

def _ioc(direction, nr, size):
    return (direction << 30) | (size << 16) | (ord("W") << 8) | nr


AT32_IOC_DS2431_WINDOW = _ioc(3, 6, 34)  # _IOWR('W', 6, window), size 34
AT32_IOC_DS2431_READ = _ioc(3, 2, 9)    # _IOWR('W', 2, ds2431_req)
AT32_IOC_DS2413_READ = _ioc(2, 4, 1)    # _IOR('W', 4, __u8)
AT32_IOC_DS2413_WRITE = _ioc(1, 5, 1)   # _IOW('W', 5, __u8)
AT32_IOC_DS2431_WRITE = _ioc(1, 3, 9)   # _IOW('W', 3, ds2431_req)


class RawReq(ctypes.Structure):
    _fields_ = [("ctrl", ctypes.c_uint8), ("tx_len", ctypes.c_uint8),
                ("rx_len", ctypes.c_uint8), ("pullup_ms", ctypes.c_uint16),
                ("tx", ctypes.c_uint8 * 25), ("rx", ctypes.c_uint8 * 32),
                ("flags", ctypes.c_uint8), ("status", ctypes.c_uint8)]


class WinReq(ctypes.Structure):
    _fields_ = [("offset", ctypes.c_uint8), ("len", ctypes.c_uint8),
                ("data", ctypes.c_uint8 * 32)]


class Ds2431Req(ctypes.Structure):
    _fields_ = [("block", ctypes.c_uint8), ("data", ctypes.c_uint8 * 8)]


AT32_IOC_RAW_XFER = _ioc(3, 1, ctypes.sizeof(RawReq))


def raw_xfer(fd, ctrl=0, tx=b"", rx_len=0, pullup_ms=0):
    req = RawReq()
    req.ctrl = ctrl
    req.tx_len = len(tx)
    req.rx_len = rx_len
    req.pullup_ms = pullup_ms
    for i, b in enumerate(tx):
        req.tx[i] = b
    do_ioctl(fd, AT32_IOC_RAW_XFER, ctypes.addressof(req))
    return req


def ds2431_window(fd, offset, length):
    w = WinReq(offset, length)
    do_ioctl(fd, AT32_IOC_DS2431_WINDOW, ctypes.addressof(w))
    return bytes(w.data[:length])


def ds2431_read_all(fd):
    out = bytearray()
    for off in range(0, 128, 32):
        out += ds2431_window(fd, off, 32)
    return bytes(out)


def ds2431_write(fd, block, data):
    req = Ds2431Req(block)
    for i, b in enumerate(data):
        req.data[i] = b
    do_ioctl(fd, AT32_IOC_DS2431_WRITE, ctypes.addressof(req))


def ds2413_read(fd):
    import ctypes as C
    v = C.c_uint8(0)
    do_ioctl(fd, AT32_IOC_DS2413_READ, C.addressof(v))
    return v.value


def ds2413_write(fd, value):
    import ctypes as C
    v = C.c_uint8(value)
    do_ioctl(fd, AT32_IOC_DS2413_WRITE, C.addressof(v))


def read_file(path):
    with open(path, "rb") as fh:
        return fh.read()


def suite_driver(s):
    fd = os.open(RAW_DEV, os.O_RDWR)
    try:
        def d20():
            with open(SYSFS + "/version") as fh:
                v = int(fh.read().strip())
            with open(SYSFS + "/devices") as fh:
                dev = fh.read().strip()
            return v == D["AT32_MAP_VERSION"] and "devices=" in dev, \
                "version=%d %s" % (v, dev)
        s.run("V20", "sysfs version/devices", d20)

        def d21():
            temps = []
            for root, dirs, files in os.walk(FUSE_ROOT + "/devices"):
                if "temperature" in files:
                    with open(os.path.join(root, "temperature")) as fh:
                        temps.append(int(fh.read().strip()))
            ok = len(temps) == 7 and all(-55000 < t < 125000 for t in temps)
            return ok, "%d temps %s" % (len(temps), temps)
        s.run("V21", "7 DS18B20 temperatures", d21)

        def d22():
            a = ds2431_read_all(fd)
            b = ds2431_read_all(fd)
            return a == b, "md5 %s" % __import__("hashlib").md5(a).hexdigest()
        s.run("V22", "DS2431 windows stable", d22)

        def d23():
            v = ds2413_read(fd)
            # latch bits are at 1 and 3 on this bench
            latches = ((v >> 1) & 1) | (((v >> 3) & 1) << 1)
            return v in (0xf0, 0xd2, 0x78, 0x5a), "0x%02x latches=%d" % (v, latches)
        s.run("V23", "DS2413 state", d23)

        def d24():
            orig = ds2413_read(fd)
            ol = ((orig >> 1) & 1) | (((orig >> 3) & 1) << 1)
            seen = {}
            try:
                for v in range(4):
                    ds2413_write(fd, v)
                    time.sleep(0.35)
                    seen[v] = ds2413_read(fd)
            finally:
                ds2413_write(fd, ol)
                time.sleep(0.35)
            restored = ds2413_read(fd)
            mapping = {0: 0xf0, 1: 0xd2, 2: 0x78, 3: 0x5a}
            ok = all(seen.get(v) == mapping[v] for v in range(4))
            return ok and restored == orig, "seen=%s restored=0x%02x" % \
                ({k: "0x%02x" % v for k, v in seen.items()}, restored)
        s.run("V24", "DS2413 output 0..3", d24)

        def d25():
            with open(SYSFS + "/pio") as fh:
                v = fh.read().strip()
            return v.startswith("0x"), v
        s.run("V25", "sysfs pio", d25)

        def d26():
            with open(SYSFS + "/speed") as fh:
                speed = fh.read().strip()
            with open(SYSFS + "/reset", "w") as fh:
                fh.write("1")
            time.sleep(3.0)
            with open(SYSFS + "/version") as fh:
                v = int(fh.read().strip())
            # The bridge reset returns the speed register to its default; put
            # the bench back on the speed the suite started with.
            with open(SYSFS + "/speed", "w") as fh:
                fh.write(speed)
            time.sleep(0.3)
            return v == D["AT32_MAP_VERSION"], "version=%d speed=%s" % (v, speed)
        s.run("V26", "bridge reset recovery", d26)

        def d27():
            path = os.path.join(FUSE_ROOT, "bridge", "rtc")
            t0 = int(read_file(path).strip())
            # A freshly booted bridge may have an unset RTC (0); writing a
            # valid Unix time initializes it.
            base = t0 if t0 >= 1000000000 else int(time.time())
            with open(path, "w") as fh:
                fh.write(str(base + 1))
            time.sleep(1.3)
            t1 = int(read_file(path).strip())
            return base + 1 <= t1 <= base + 6, "%d -> %d" % (base, t1)
        s.run("V27", "RTC read/write", d27)

        def d28():
            req = raw_xfer(fd, ctrl=0, tx=b"", rx_len=0)
            ok = ((req.flags & D["MB_FLAG_DONE"]) and
                  (req.flags & D["MB_FLAG_PRESENCE"]) and
                  req.status == D["OW_OK"])
            return ok, "flags=0x%02x status=%d" % (req.flags, req.status)
        s.run("V28", "raw mailbox reset", d28)

        def d29():
            orig = ds2431_window(fd, 112, 8)
            pattern = bytes([0x5a, 0xa5, 0x11, 0x22,
                             0x33, 0x44, 0x55, 0x66])
            try:
                ds2431_write(fd, 14, pattern)
                time.sleep(0.4)
                got = ds2431_window(fd, 112, 8)
            finally:
                ds2431_write(fd, 14, orig)
                time.sleep(0.4)
            restored = ds2431_window(fd, 112, 8)
            return got == pattern and restored == orig, \
                "write=%s restore=%s" % (got.hex(), restored.hex())
        s.run("V29", "DS2431 write/restore", d29)

        def d30():
            m = read_file(SYSFS + "/raw")
            count = min(m[4], 16)
            with open(SYSFS + "/selected") as fh:
                orig = int(fh.read().strip())
            ok = True
            seen = []
            try:
                for idx in range(count):
                    with open(SYSFS + "/selected", "w") as fh:
                        fh.write(str(idx))
                    got = None
                    for _ in range(16):
                        time.sleep(0.25)
                        m = read_file(SYSFS + "/raw")
                        if (m[0x61] & 0x0F) != idx:
                            continue
                        sp = m[0x70:0x79]
                        if sp != b"\xff" * 9 and crc8_dallas(sp[:8]) == sp[8]:
                            got = sp.hex()
                            break
                    seen.append(got)
                    ok = ok and got is not None
            finally:
                with open(SYSFS + "/selected", "w") as fh:
                    fh.write(str(orig))
            return ok, "sensors=%d ok=%d/%d" % \
                (count, sum(1 for v in seen if v), count)
        s.run("V30", "selected scratchpad", d30)

        def d31():
            try:
                out = read_file(SYSFS + "/scratchpads").decode()
            except OSError as e:
                return False, "scratchpads: %s" % e
            lines = [l for l in out.splitlines() if l.strip()]
            ok = len(lines) == 7 and all(
                ("th=" in l and "tl=" in l and "cfg=" in l and "crc=ok" in l)
                for l in lines)
            return ok, "%d lines" % len(lines)
        s.run("V31", "scratchpad bank", d31)

        def d32():
            hw = None
            for name in os.listdir("/sys/class/hwmon"):
                base = "/sys/class/hwmon/" + name
                try:
                    if read_file(base + "/name").decode().strip() == "at32f421":
                        hw = base
                        break
                except OSError:
                    continue
            if not hw:
                return False, "no at32f421 hwmon"
            try:
                mx = int(read_file(hw + "/temp1_max").decode().strip())
                mn = int(read_file(hw + "/temp1_min").decode().strip())
            except OSError as e:
                return False, "hwmon max/min: %s" % e
            return mx != 0 or mn != 0, "max=%d min=%d" % (mx, mn)
        s.run("V32", "hwmon TH/TL", d32)

        def d33():
            failures = []

            req = RawReq()
            req.tx_len = D["REG_RAW_TX_MAX"] + 1
            if ioctl_errno(fd, AT32_IOC_RAW_XFER,
                           ctypes.addressof(req)) != errno.EINVAL:
                failures.append("tx_len")

            req = RawReq()
            req.rx_len = D["REG_RAW_RX_MAX"] + 1
            if ioctl_errno(fd, AT32_IOC_RAW_XFER,
                           ctypes.addressof(req)) != errno.EINVAL:
                failures.append("rx_len")

            req = Ds2431Req(16)
            if ioctl_errno(fd, AT32_IOC_DS2431_READ,
                           ctypes.addressof(req)) != errno.EINVAL:
                failures.append("read block")
            if ioctl_errno(fd, AT32_IOC_DS2431_WRITE,
                           ctypes.addressof(req)) != errno.EINVAL:
                failures.append("write block")

            win = WinReq(1, 8)
            if ioctl_errno(fd, AT32_IOC_DS2431_WINDOW,
                           ctypes.addressof(win)) != errno.EINVAL:
                failures.append("misaligned window")
            win = WinReq(0, 33)
            if ioctl_errno(fd, AT32_IOC_DS2431_WINDOW,
                           ctypes.addressof(win)) != errno.EINVAL:
                failures.append("oversize window")

            if ioctl_errno(fd, AT32_IOC_RAW_XFER, 0) != errno.EFAULT:
                failures.append("null arg")
            if ioctl_errno(fd, _ioc(0, 99, 0), 0) != errno.ENOTTY:
                failures.append("unknown ioctl")

            return not failures, "ok" if not failures else ",".join(failures)
        s.run("V33", "ioctl argument validation", d33)

        def d34():
            opened = []
            try:
                for _ in range(64):
                    opened.append(os.open(RAW_DEV, os.O_RDWR))
            finally:
                for handle in opened:
                    os.close(handle)
            with open(SYSFS + "/version") as fh:
                version = int(fh.read().strip())
            return version == D["AT32_MAP_VERSION"], "64 simultaneous opens"
        s.run("V34", "open/close lifetime", d34)
    finally:
        os.close(fd)


# ---------------------------------------------------------------- fuse

def suite_fuse(s):
    eep = None
    for root, dirs, files in os.walk(FUSE_ROOT + "/devices"):
        if "eeprom" in files:
            eep = os.path.join(root, "eeprom")
            break
    state = None
    output = None
    latches = None
    pins = None
    for root, dirs, files in os.walk(FUSE_ROOT + "/devices"):
        if "state" in files:
            state = os.path.join(root, "state")
            output = os.path.join(root, "output")
            latches = os.path.join(root, "latches")
            pins = os.path.join(root, "pins")
            break

    def f30():
        if not eep:
            return False, "no eeprom"
        sh(["systemctl", "restart", "1wirefs.service"], 30)
        time.sleep(2)
        t0 = time.monotonic()
        a = read_file(eep)
        t1 = time.monotonic()
        b = read_file(eep)
        t2 = time.monotonic()
        cold = int((t1 - t0) * 1000)
        warm = int((t2 - t1) * 1000)
        return len(a) == 128 and a == b and cold < 5000 and warm < 300, \
            "len=%d cold=%dms warm=%dms" % (len(a), cold, warm)
    s.run("F30", "EEPROM cold/warm + stable", f30)

    def f31():
        if not eep:
            return False, "no eeprom"
        orig = read_file(eep)
        if len(orig) != 128:
            return False, "short eeprom"
        pattern = bytes([0x5a, 0xa5, 0x11, 0x22,
                         0x33, 0x44, 0x55, 0x66])
        with open(eep, "r+b") as fh:
            fh.seek(112)
            fh.write(pattern)
        data = read_file(eep)
        got = data[112:120]
        with open(eep, "r+b") as fh:
            fh.seek(112)
            fh.write(orig[112:120])
        restored = read_file(eep)[112:120]
        return got == pattern and restored == orig[112:120], \
            "write=%s restore=%s" % (got.hex(), restored.hex())
    s.run("F31", "EEPROM write/restore", f31)

    def f32():
        if not state:
            return False, "no state"
        vals = []
        t0 = time.monotonic()
        for _ in range(10):
            vals.append(read_file(state).strip())
        ms = (time.monotonic() - t0) * 1000 / 10
        return len(set(vals)) == 1 and ms < 250, "%s avg=%.0fms" % (vals[0], ms)
    s.run("F32", "state latency/stable", f32)

    def f33():
        import concurrent.futures as cf
        errors = []
        temps = []
        if os.path.isdir(FUSE_ROOT + "/devices"):
            for root, dirs, files in os.walk(FUSE_ROOT + "/devices"):
                if "temperature" in files:
                    temps.append(os.path.join(root, "temperature"))

        def work(n):
            for _ in range(n):
                try:
                    for p in temps:
                        read_file(p)
                    if state:
                        read_file(state)
                except OSError as exc:
                    errors.append(str(exc))

        with cf.ThreadPoolExecutor(max_workers=8) as ex:
            list(ex.map(work, [20] * 8))
        return not errors, "errors=%d" % len(errors)
    s.run("F33", "8 concurrent readers", f33)

    def f34():
        out = {}
        for name in ("version", "devices", "health", "speed"):
            try:
                out[name] = read_file(os.path.join(FUSE_ROOT, "bridge", name)).strip().decode()
            except OSError as exc:
                return False, "%s: %s" % (name, exc)
        return out["version"] == str(D["AT32_MAP_VERSION"]), str(out)
    s.run("F34", "bridge files", f34)

    def f35():
        if not all((state, output, latches, pins)):
            return False, "no DS2413 files"
        raw = int(read_file(state).strip(), 0)
        orig = ((raw >> 1) & 1) | (((raw >> 3) & 1) << 1)
        try:
            seen = {}
            for v in range(4):
                with open(output, "w") as fh:
                    fh.write(str(v))
                lat = pin = -1
                for _ in range(10):
                    time.sleep(0.3)
                    lat = int(read_file(latches).strip())
                    pin = int(read_file(pins).strip())
                    if lat == v:
                        break
                if lat != v or pin > 3:
                    return False, "v=%d latches=%d pins=%d" % (v, lat, pin)
                seen[v] = lat
        finally:
            with open(output, "w") as fh:
                fh.write(str(orig))
            for _ in range(10):
                time.sleep(0.3)
                if int(read_file(latches).strip()) == orig:
                    break
        return True, "latches=%s restored=%d" % (seen, orig)
    s.run("F35", "DS2413 latches/pins", f35)

    def f36():
        slaves = []
        for root, dirs, files in os.walk(FUSE_ROOT + "/devices"):
            if "w1_slave" in files:
                slaves.append(os.path.join(root, "w1_slave"))
        if not slaves:
            return False, "no w1_slave"
        for path in slaves:
            text = read_file(path).decode("ascii", "replace")
            lines = text.strip().splitlines()
            if len(lines) != 2:
                return False, "%s: %d lines" % (path, len(lines))
            head, second = lines
            hexpart, _, tail = head.partition(" : crc=")
            words = hexpart.split()
            if len(words) != 9 or any(len(w) != 2 for w in words):
                return False, "%s: %r" % (path, hexpart)
            crc_txt, _, verdict = tail.partition(" ")
            if len(crc_txt) != 2 or verdict != "YES":
                return False, "%s: crc=%s" % (path, tail)
            stamp, _, tpart = second.partition(" t=")
            if stamp.split() != words:
                return False, "%s: mismatch" % path
            try:
                mc = int(tpart)
            except ValueError:
                return False, "%s: t=%r" % (path, tpart)
            ref = os.path.join(os.path.dirname(path), "temperature")
            try:
                want = read_file(ref).decode().strip()
            except OSError:
                want = "invalid"
            if want != "invalid" and abs(mc - int(want)) > 2000:
                return False, "%s: t=%d vs %s" % (path, mc, want)
        return True, "%d slaves crc=YES" % len(slaves)
    s.run("F36", "w1_slave format/CRC", f36)


# ---------------------------------------------------------------- lifecycle

def suite_lifecycle(s):
    def healthy():
        try:
            with open(SYSFS + "/version") as fh:
                ver = int(fh.read().strip())
            with open(os.path.join(FUSE_ROOT, "bridge", "version")) as fh:
                fver = int(fh.read().strip())
            return ver == D["AT32_MAP_VERSION"] and fver == ver
        except (OSError, ValueError):
            return False

    def l01():
        sh(["systemctl", "restart", "at32f421-w1.service"], timeout=30)
        time.sleep(1.0)
        start_fuse()
        return healthy(), "service restart"
    s.run("L01", "restart at32f421-w1", l01)

    def l02():
        sh(["systemctl", "kill", "-s", "KILL", "1wirefs.service"], timeout=15)
        for _ in range(50):
            time.sleep(0.2)
            if healthy():
                return True, "systemd restarted 1wirefs"
        return False, "FUSE did not come back"
    s.run("L02", "SIGKILL 1wirefs -> restart", l02)

    def l03():
        stop_fuse()
        # Unbind first: the i2c client holds a reference, so a bare rmmod
        # would fail and silently leave the old module loaded.
        sh("echo %s > %s/unbind" % (CLIENT, DRIVER), timeout=15)
        time.sleep(0.3)
        sh(["rmmod", "at32f421_w1"], timeout=30)
        time.sleep(0.5)
        sh(["systemctl", "restart", "at32f421-w1.service"], timeout=30)
        time.sleep(1.0)
        if not wait_file(SYSFS + "/version", 10):
            return False, "client did not bind"
        start_fuse()
        return healthy(), "unbind/rmmod/modprobe"
    s.run("L03", "module reload", l03)

    def l04():
        sh(["systemctl", "restart", "1wirefs.service"], timeout=30)
        for _ in range(50):
            time.sleep(0.1)
            if healthy():
                return True, "FUSE restart"
        return False, "FUSE did not mount"
    s.run("L04", "FUSE restart", l04)

    def l05():
        old = 946684800  # 2000-01-01
        drv = "/sys/bus/i2c/drivers/at32f421_w1"
        with open(SYSFS + "/rtc", "w") as fh:
            fh.write(str(old))
        time.sleep(0.3)
        sh("echo %s > %s/unbind" % (os.path.basename(SYSFS), drv),
           timeout=15)
        time.sleep(0.5)
        sh("echo %s > %s/bind" % (os.path.basename(SYSFS), drv),
           timeout=15)
        if not wait_file(SYSFS + "/rtc", 10):
            return False, "client did not rebind"
        rtc = int(read_file(SYSFS + "/rtc").strip())
        now = int(time.time())
        return abs(rtc - now) < 120, "rtc=%d now=%d" % (rtc, now)
    s.run("L05", "RTC sync at probe", l05)

    def l06():
        base = int(time.time()) - 30
        rtc = os.path.join(SYSFS, "rtc")
        speed_path = os.path.join(SYSFS, "speed")
        try:
            speed = read_file(speed_path).strip()
        except OSError:
            speed = None
        with open(rtc, "w") as fh:
            fh.write(str(base))
        time.sleep(0.5)
        with open(os.path.join(SYSFS, "reset"), "w") as fh:
            fh.write("1")
        time.sleep(3.0)
        if not wait_file(SYSFS + "/version", 10):
            return False, "bridge did not come back"
        # The bridge reset returns REG_SPEED to its default; restore it.
        if speed:
            with open(speed_path, "w") as fh:
                fh.write(speed.decode())
            time.sleep(0.3)
        got = int(read_file(rtc).strip())
        return base <= got <= base + 120, "set=%d read=%d" % (base, got)
    s.run("L06", "RTC survives bridge reset", l06)

    def l07():
        dirs = glob.glob(os.path.join(FUSE_ROOT, "devices", "3a-*"))
        if not dirs:
            return False, "no DS2413 device"
        state = os.path.join(dirs[0], "state")
        try:
            before = read_file(state).decode().strip()
        except OSError as exc:
            return False, "before: %s" % exc

        sh("echo %s > %s/unbind" % (CLIENT, DRIVER), timeout=15)
        time.sleep(0.5)
        try:
            read_file(state)
            unbound = "read-succeeded"
        except OSError:
            unbound = "failed-as-expected"

        sh("echo %s > %s/bind" % (CLIENT, DRIVER), timeout=15)
        if not wait_file(SYSFS + "/version", 10):
            return False, "client did not rebind"
        time.sleep(0.5)
        try:
            after = read_file(state).decode().strip()
        except OSError as exc:
            return False, "after rebind: %s" % exc

        return (unbound == "failed-as-expected" and after.startswith("0x")), \
            "%s -> %s -> %s" % (before, unbound, after)
    s.run("L07", "1wirefs recovers after rebind", l07)


# ---------------------------------------------------------------- fault

def arm_fault(i2c, code):
    # The unlock key and the code must be in one frame: the window is 10 ms.
    i2c.write_reg(reg("REG_FAULT"), [0xA5, code])


def suite_fault(s):
    i2c = I2C()
    codes = [
        (1, "bit flip"), (3, "skip byte"), (4, "extra frame"),
        (5, "drop frame"), (8, "stall"), (9, "abort"),
        (10, "manager stall"),
    ]
    try:
        for code, name in codes:
            def one(code=code):
                arm_fault(i2c, code)
                time.sleep(2.0)
                deadline = time.monotonic() + 6
                why = "no map"
                while time.monotonic() < deadline:
                    try:
                        m = i2c.read_map()
                        ok, why = map_valid(m)
                        if ok:
                            return True, "recovered"
                    except OSError as exc:
                        why = str(exc)
                    time.sleep(0.25)
                return False, why
            s.run("X%02d" % code, "fault %s" % name, one)
    finally:
        i2c.close()


# ---------------------------------------------------------------- soak

def suite_soak(s, minutes):
    deadline = time.monotonic() + minutes * 60
    temps = []
    state = None
    eep = None
    for root, dirs, files in os.walk(FUSE_ROOT + "/devices"):
        if "temperature" in files:
            temps.append(os.path.join(root, "temperature"))
        if "state" in files:
            state = os.path.join(root, "state")
        if "eeprom" in files:
            eep = os.path.join(root, "eeprom")
    raw = os.path.join(SYSFS, "raw")
    lat = {"temp": [], "state": [], "raw": [], "eeprom": []}
    errors = {"temp": 0, "state": 0, "raw": 0, "eeprom": 0}
    stop = threading.Event()
    lock = threading.Lock()

    def worker(name, path, period):
        while not stop.is_set():
            t0 = time.monotonic()
            try:
                if name == "temp":
                    for p in temps:
                        read_file(p)
                else:
                    read_file(path)
                ok = True
            except OSError:
                ok = False
            dt = (time.monotonic() - t0) * 1000
            with lock:
                if ok:
                    if len(lat[name]) < 200000:
                        lat[name].append(dt)
                else:
                    errors[name] += 1
            time.sleep(period)

    threads = []
    if temps:
        threads.append(threading.Thread(target=worker, args=("temp", None, 0.2), daemon=True))
    if state:
        threads.append(threading.Thread(target=worker, args=("state", state, 0.2), daemon=True))
    if eep:
        threads.append(threading.Thread(target=worker, args=("eeprom", eep, 0.5), daemon=True))
    if os.path.exists(raw):
        threads.append(threading.Thread(target=worker, args=("raw", raw, 0.2), daemon=True))
    for t in threads:
        t.start()

    rss0 = fuse_rss()
    dmesg0 = dmesg_errors()
    while time.monotonic() < deadline:
        time.sleep(5)
    stop.set()
    for t in threads:
        t.join(timeout=5)
    rss1 = fuse_rss()
    dmesg1 = dmesg_errors()

    def stats(v):
        if not v:
            return {}
        v = sorted(v)
        def pct(p):
            return v[min(len(v) - 1, int(len(v) * p))]
        return {"n": len(v), "p50": round(pct(0.50), 1),
                "p95": round(pct(0.95), 1), "p99": round(pct(0.99), 1),
                "max": round(v[-1], 1)}

    detail = {
        "minutes": minutes,
        "errors": errors,
        "latency_ms": {k: stats(v) for k, v in lat.items()},
        "fuse_rss_kb": [rss0, rss1],
        "dmesg_new": len(dmesg1) - len(dmesg0),
        "failed_units": failed_units(),
    }
    ok = sum(errors.values()) == 0 and len(dmesg1) <= len(dmesg0) and \
        detail["failed_units"] == 0
    if rss0 and rss1:
        ok = ok and rss1 <= rss0 * 1.15 + 4096
    s.check("S01", "soak %d min" % minutes, ok, json.dumps(detail))


def fuse_rss():
    p = sh(["systemctl", "show", "-p", "MainPID", "--value", "1wirefs.service"])
    if not p or p.returncode != 0:
        return 0
    pid = p.stdout.strip()
    if not pid or pid == "0":
        return 0
    try:
        with open("/proc/%s/status" % pid) as fh:
            for line in fh:
                if line.startswith("VmRSS:"):
                    return int(line.split()[1])
    except OSError:
        pass
    return 0


def dmesg_errors():
    p = sh(["dmesg"], timeout=15)
    if not p:
        return []
    bad = []
    for line in p.stdout.splitlines():
        low = line.lower()
        if any(k in low for k in ("oops", "panic", "bug:", "warn",
                                  "call trace", "hung task", "i/o error")):
            bad.append(line)
    return bad


def failed_units():
    p = sh(["systemctl", "--failed", "--no-legend"], timeout=15)
    if not p:
        return -1
    return len([l for l in p.stdout.splitlines() if l.strip()])


def suite_w1(s):
    """Mainline w1 bus master mode (start the module with w1_master=1)."""
    def w10():
        mode = ""
        try:
            with open(SYSFS + "/mode") as fh:
                mode = fh.read().strip()
        except OSError:
            pass
        return mode == "w1", "mode=%r" % mode
    s.run("W10", "w1-master mode active", w10)

    def w11():
        devs = sorted(glob.glob("/sys/bus/w1/devices/28-*"))
        return bool(devs), "ds18b20=%s" % [os.path.basename(d) for d in devs]
    s.run("W11", "mainline DS18B20 discovered", w11)

    def w12():
        devs = sorted(glob.glob("/sys/bus/w1/devices/28-*"))
        vals = []
        for d in devs:
            for name in ("temperature", "w1_slave"):
                path = os.path.join(d, name)
                if os.path.exists(path):
                    with open(path) as fh:
                        vals.append((name, fh.read().strip().splitlines()[-1]))
                    break
        ok = bool(vals) and all(("t=" in v) or v.lstrip("-").isdigit()
                                for _, v in vals)
        return ok, str(vals[:3])
    s.run("W12", "DS18B20 readable via w1 core", w12)

    def w13():
        devs = sorted(glob.glob("/sys/bus/w1/devices/3a-*") +
                      glob.glob("/sys/bus/w1/devices/2d-*"))
        return bool(devs), "devices=%s" % [os.path.basename(d) for d in devs]
    s.run("W13", "w1 family drivers bound", w13)


# ---------------------------------------------------------------- main

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("modes", nargs="*", default=["all"],
                    choices=["all", "direct", "driver", "fuse", "lifecycle",
                             "fault", "soak", "w1"])
    ap.add_argument("--minutes", type=int, default=20)
    ap.add_argument("--json", default="")
    ap.add_argument("--seed", type=int, default=1)
    args = ap.parse_args()
    random.seed(args.seed)
    modes = args.modes or ["all"]
    if "all" in modes:
        modes = ["driver", "fuse", "lifecycle", "direct", "fault", "soak"]

    suites = []
    for mode in modes:
        print("\n== %s ==" % mode)
        if mode == "soak":
            s = Suite("soak")
            suite_soak(s, args.minutes)
            suites.append(s)
            continue
        s = Suite(mode)
        if mode in ("direct", "fault"):
            stop_fuse()
            if not unbind_driver():
                s.check("SETUP", "unbind driver", False)
                suites.append(s)
                start_fuse()
                continue
            try:
                (suite_direct if mode == "direct" else suite_fault)(s)
            finally:
                try:
                    bind_driver()
                except OSError:
                    pass
                start_fuse()
        elif mode == "driver":
            suite_driver(s)
        elif mode == "fuse":
            suite_fuse(s)
        elif mode == "lifecycle":
            suite_lifecycle(s)
        elif mode == "w1":
            suite_w1(s)
        suites.append(s)

    total = sum(len(s.results) for s in suites)
    failed = sum(1 for s in suites for r in s.results if not r["ok"])
    print("\nSUMMARY: %d checks, %d failed" % (total, failed))
    if args.json:
        with open(args.json, "w") as fh:
            json.dump({"when": time.strftime("%Y-%m-%dT%H:%M:%S"),
                       "host": os.uname().nodename,
                       "suites": [{"name": s.name, "results": s.results} for s in suites],
                       "total": total, "failed": failed}, fh, indent=2)
        print("report: %s" % args.json)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
