#!/usr/bin/env python3
"""AT32F421 1-Wire web console (stdlib only)."""
import argparse
import ctypes
import fcntl
import http.server
import json
import os
import re
import socket
import threading
import time

SYSFS_I2C = "/sys/bus/i2c/devices"
FUSE = "/run/1wire"
RAW_DEV = "/dev/at32f421_raw"
MAP_SIZE = 256
MAILBOX_SIZE = 64

# 1-Wire family codes, validated against protocol/at32f421_manifest.json.
FAMILY_DS18B20 = 0x28
FAMILY_DS2431 = 0x2D
FAMILY_DS2413 = 0x3A

# Capability bits from protocol/at32f421_regs.h (REG_INFO_CAPS).
CAP_RAW_MAILBOX = 0x001
CAP_STRONG_PULLUP = 0x002
CAP_PARASITE = 0x004
CAP_SCRATCHPAD_BANK = 0x008
CAP_RTC = 0x010
CAP_EEPROM_WRITE = 0x020
CAP_PIO = 0x040
CAP_SEARCH = 0x080
CAP_TOUCH = 0x100
CAP_400K = 0x200
CAP_W1_MASTER = 0x400
CAP_FAULT_INJECT = 0x800

# ---- ctypes ABI mirror of protocol/at32f421_ioctl.h ----
class RawReq(ctypes.Structure):
    _fields_ = [
        ("ctrl", ctypes.c_uint8),
        ("tx_len", ctypes.c_uint8),
        ("rx_len", ctypes.c_uint8),
        ("pullup_ms", ctypes.c_uint16),
        ("tx", ctypes.c_uint8 * 25),
        ("rx", ctypes.c_uint8 * 32),
        ("flags", ctypes.c_uint8),
        ("status", ctypes.c_uint8),
    ]

class WinReq(ctypes.Structure):
    _fields_ = [
        ("offset", ctypes.c_uint8),
        ("len", ctypes.c_uint8),
        ("data", ctypes.c_uint8 * 32),
    ]

class Ds2431Req(ctypes.Structure):
    _fields_ = [
        ("block", ctypes.c_uint8),
        ("data", ctypes.c_uint8 * 8),
    ]

# ioctl numbers
_libc = ctypes.CDLL("libc.so.6", use_errno=True)
_libc.ioctl.argtypes = [ctypes.c_int, ctypes.c_ulong, ctypes.c_void_p]
_libc.ioctl.restype = ctypes.c_int

def _ioc(direction, nr, size):
    # _IO / _IOW / _IOR / _IOWR with magic 'W'
    return (direction << 30) | (size << 16) | (ord("W") << 8) | nr

def _ioctl(fd, request, arg):
    # libc ioctl takes an unsigned long request; fcntl.ioctl limits it to int.
    r = _libc.ioctl(fd, ctypes.c_ulong(request), arg)
    if r < 0:
        raise OSError(ctypes.get_errno(), os.strerror(ctypes.get_errno()))
    return r

IOC_RAW_XFER = _ioc(3, 1, ctypes.sizeof(RawReq))          # _IOWR
IOC_DS2431_READ = _ioc(3, 2, ctypes.sizeof(Ds2431Req))
IOC_DS2431_WRITE = _ioc(1, 3, ctypes.sizeof(Ds2431Req))   # _IOW
IOC_DS2413_READ = _ioc(2, 4, 1)                            # _IOR
IOC_DS2413_WRITE = _ioc(1, 5, 1)                           # _IOW
IOC_DS2431_WINDOW = _ioc(3, 6, ctypes.sizeof(WinReq))

# ---- helpers ----
def read_file(path, n=None):
    try:
        with open(path, "rb") as f:
            return f.read() if n is None else f.read(n)
    except OSError:
        return None

def read_text(path):
    b = read_file(path)
    if b is None:
        return None
    try:
        return b.decode().strip()
    except UnicodeDecodeError:
        return None

def bridge_path():
    bus = int(os.environ.get("AT32WEB_BUS", "3"))
    addr = int(os.environ.get("AT32WEB_ADDR", "0x42"), 0)
    return "/sys/bus/i2c/devices/%d-%04x" % (bus, addr), bus, addr

BRIDGE, BUS, ADDR = bridge_path()

def discover_raw_dev(bridge):
    override = os.environ.get("AT32WEB_RAW")
    if override:
        return override
    name = read_text(os.path.join(bridge, "raw_dev"))
    if name and "/" not in name:
        return "/dev/" + name
    return RAW_DEV

# Last commanded DS2413 latch value (0..3).  Used for the switch state so a
# lagging periodic sample cannot make the toggles flicker.
LAST_PIO = None

# Shared short-lived caches.  Several SSE clients poll at 1 Hz; serving them
# from one snapshot avoids re-reading the same sysfs files N times.
_STATUS_CACHE = (0.0, None)
_STATUS_LOCK = threading.Lock()
_SYS_CACHE = (0.0, None)
_SYS_LOCK = threading.Lock()
_STREAM_SEM = threading.Semaphore(4)
_EEPROM_PATH = None

def read_bridge_info():
    info = {}
    for key in ("bridge_id", "fw_version", "caps", "mode", "raw_dev"):
        val = read_text(os.path.join(BRIDGE, key))
        if val is not None:
            info[key] = val
    caps = info.get("caps")
    if caps is not None:
        try:
            info["caps_value"] = int(caps, 0)
        except ValueError:
            pass
    return info

def bridge_caps_value():
    info = read_bridge_info()
    caps = info.get("caps_value")
    return caps if isinstance(caps, int) else None


def has_cap(bit):
    """True when the bridge advertises the capability (legacy = all allowed)."""
    caps = bridge_caps_value()
    return caps is None or bool(caps & bit)


def snapshot_mode():
    """False while the driver runs in mainline w1-master mode."""
    mode = read_text(os.path.join(BRIDGE, "mode"))
    return mode is None or mode.strip() != "w1"


def read_map():
    p = os.path.join(BRIDGE, "raw")
    b = read_file(p)
    if b is None or len(b) != MAP_SIZE:
        return None
    return b

def read_mailbox():
    p = os.path.join(BRIDGE, "mailbox")
    b = read_file(p)
    if b is None or len(b) != MAILBOX_SIZE:
        return None
    return b

def map_temp_mc(m, i):
    """Decode REG_TEMP[i] as a signed DS18B20 value.

    The register is a signed int16 and the driver truncates toward zero, so
    raw -1 is -62 mC, not -63.  0x8000 means "no conversion".
    """
    off = 0x10 + 2 * i
    raw = int.from_bytes(m[off:off + 2], "little", signed=True)
    if raw == -32768:
        return None
    if raw < 0:
        return -((-raw * 1000) // 16)
    return (raw * 1000) // 16

def read_temps():
    # The bridge map is the only source: the driver intentionally does not
    # register w1 slaves.  REG_DS18B20 (0x04) is the sensor count; REG_TEMP
    # (0x10) holds up to 16 int16 readings, and the ROM table (0x80) gives
    # the matching 28-... ids.
    out = []
    m = read_map()
    if m is None:
        return out
    cnt = m[4]
    if cnt > 16:
        cnt = 16
    roms = []
    for slot in range(16):
        off = 0x80 + 8 * slot
        if off + 8 > len(m):
            break
        rom = m[off:off + 8]
        if rom[0] != FAMILY_DS18B20:
            continue
        roms.append("%02x-%s" % (rom[0], "".join("%02x" % b for b in rom[1:])))
    for i in range(cnt):
        mc = map_temp_mc(m, i)
        dev = roms[i] if i < len(roms) else "temp%u" % (i + 1)
        out.append({"id": dev, "mc": mc})
    return out

def read_pio():
    t = read_text(os.path.join(BRIDGE, "pio"))
    if t is None:
        return None, None
    if t.startswith("invalid"):
        return None, "invalid"
    try:
        return int(t, 0), t
    except ValueError:
        return None, t

def decode_latches(raw):
    if raw is None:
        return None, None
    latches = ((raw >> 1) & 1) | (((raw >> 3) & 1) << 1)
    pins = (raw & 1) | (((raw >> 2) & 1) << 1)
    return latches, pins

def ioctl_ds2431_window(offset, length):
    fd = os.open(RAW_DEV, os.O_RDWR | os.O_CLOEXEC)
    try:
        win = WinReq()
        win.offset = offset
        win.len = length
        r = _ioctl(fd, IOC_DS2431_WINDOW, ctypes.addressof(win))
        if r < 0:
            raise OSError(-r, "ds2431 window ioctl failed")
        return list(win.data[:length])
    finally:
        os.close(fd)

def eeprom_fuse_path():
    global _EEPROM_PATH
    if _EEPROM_PATH and os.path.exists(_EEPROM_PATH):
        return _EEPROM_PATH
    for root, dirs, files in os.walk(FUSE + "/devices"):
        if "eeprom" in files:
            _EEPROM_PATH = os.path.join(root, "eeprom")
            return _EEPROM_PATH
    return None

def read_eeprom():
    # Prefer the FUSE cache: it is shared with dense.py and avoids four raw
    # ioctls on every /api/eeprom call.
    p = eeprom_fuse_path()
    if p:
        b = read_file(p)
        if b is not None and len(b) == 128:
            return b
    out = []
    try:
        for off in range(0, 128, 32):
            out.extend(ioctl_ds2431_window(off, 32))
        return bytes(out) if len(out) == 128 else None
    except OSError:
        return None

def write_eeprom(block, data):
    # Writing through FUSE invalidates its cache; fall back to the ioctl if
    # the filesystem is not mounted.
    p = eeprom_fuse_path()
    if p:
        try:
            fd = os.open(p, os.O_WRONLY)
            try:
                n = os.pwrite(fd, bytes(data), block * 8)
            finally:
                os.close(fd)
            if n == 8:
                return
        except OSError:
            pass
    ioctl_ds2431_write_block(block, data)

def ioctl_raw(ctrl, tx, rx_len, pullup_ms):
    fd = os.open(RAW_DEV, os.O_RDWR | os.O_CLOEXEC)
    try:
        req = RawReq()
        req.ctrl = ctrl
        req.tx_len = len(tx)
        req.rx_len = rx_len
        req.pullup_ms = pullup_ms
        for i, b in enumerate(tx):
            req.tx[i] = b
        r = _ioctl(fd, IOC_RAW_XFER, ctypes.addressof(req))
        if r < 0:
            raise OSError(-r, "raw ioctl failed")
        return {
            "flags": req.flags,
            "status": req.status,
            "rx": list(req.rx[:rx_len]),
        }
    finally:
        os.close(fd)

def ioctl_ds2431_write_block(block, data):
    fd = os.open(RAW_DEV, os.O_RDWR | os.O_CLOEXEC)
    try:
        req = Ds2431Req()
        req.block = block
        for i, b in enumerate(data):
            req.data[i] = b
        r = _ioctl(fd, IOC_DS2431_WRITE, ctypes.addressof(req))
        if r < 0:
            raise OSError(-r, "ds2431 write ioctl failed")
        return True
    finally:
        os.close(fd)

def ioctl_ds2413_write(value):
    fd = os.open(RAW_DEV, os.O_RDWR | os.O_CLOEXEC)
    try:
        buf = (ctypes.c_uint8 * 1)(value & 0xFF)
        r = _ioctl(fd, IOC_DS2413_WRITE, ctypes.addressof(buf))
        if r < 0:
            raise OSError(-r, "ds2413 write ioctl failed")
        return True
    finally:
        os.close(fd)

# ---- DS18B20 scratchpads ----
def crc8_ds18b20(data):
    crc = 0
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = ((crc >> 1) ^ 0x8C) if (crc & 1) else (crc >> 1)
    return crc & 0xFF

def decode_scratchpad(sp):
    if len(sp) != 9:
        return None
    config = sp[4]
    return {
        "temp_c": int.from_bytes(sp[0:2], "little", signed=True) / 16.0,
        "th": sp[2] - 256 if sp[2] > 127 else sp[2],
        "tl": sp[3] - 256 if sp[3] > 127 else sp[3],
        "config": config,
        "resolution": 9 + ((config >> 5) & 3),
        "crc_ok": crc8_ds18b20(sp[:8]) == sp[8],
        "raw": list(sp),
    }

def ds18b20_base():
    m = read_map()
    if m is None:
        return []
    roms = []
    for slot in range(16):
        off = 0x80 + 8 * slot
        if off + 8 > len(m):
            break
        rom = m[off:off + 8]
        if rom[0] == FAMILY_DS18B20:
            roms.append(rom)
    sensors = []
    cnt = min(m[4], 16, len(roms))
    for i in range(cnt):
        sensors.append({
            "index": i,
            "rom": "%02x-%s" % (roms[i][0],
                                "".join("%02x" % b for b in roms[i][1:])),
            "temp_mc": map_temp_mc(m, i),
            "status": m[0x30 + i] if 0x30 + i < len(m) else 0xFF,
        })
    return sensors

def ds18b20_snapshot():
    # A direct Match ROM + Read Scratchpad is fast and does not disturb the
    # manager's selected sensor.
    base = ds18b20_base()
    for s in base:
        rom = bytes.fromhex(s["rom"].replace("-", ""))
        s["scratch"] = None
        for attempt in range(3):
            # Back-to-back frames can be dropped by the bridge; a short gap
            # makes every sensor answer reliably.
            time.sleep(0.05 if attempt else 0.02)
            try:
                r = ioctl_raw(0, [0x55] + list(rom) + [0xBE], 9, 0)
            except OSError:
                continue
            if r.get("status") == 0 and len(r.get("rx", [])) == 9:
                sp = decode_scratchpad(bytes(r["rx"]))
                if sp and sp["crc_ok"]:
                    s["scratch"] = sp
                    break
                s["scratch"] = sp
    return {"sensors": base, "refreshing": False, "ts": time.time()}

# ---- status aggregator ----
def status():
    m = read_map()
    pio_raw, pio_text = read_pio()
    latches, pins = decode_latches(pio_raw)
    temps = read_temps()
    health = read_text(os.path.join(BRIDGE, "health"))
    speed = read_text(os.path.join(BRIDGE, "speed"))
    rtc = read_text(os.path.join(BRIDGE, "rtc"))
    version = read_text(os.path.join(BRIDGE, "version"))
    devices = read_text(os.path.join(BRIDGE, "devices"))
    paused = read_text(os.path.join(FUSE, "bridge", "paused"))
    if paused is None:
        paused = read_text(os.path.join(BRIDGE, "paused"))
    if paused is None and m is not None:
        paused = "1" if (m[0x65] & 0x80) else "0"
    try:
        host_now = int(time.time())
    except Exception:
        host_now = None
    try:
        rtc_val = int(rtc) if rtc else None
    except ValueError:
        rtc_val = None
    health_byte = None
    err_bus = None
    if health:
        for tok in health.split():
            if tok.startswith("health="):
                health_byte = int(tok.split("=")[1], 0)
            elif tok.startswith("err_bus="):
                err_bus = int(tok.split("=")[1])
    return {
        "ts": time.time(),
        "host_now": host_now,
        "version": version,
        "devices": devices,
        "health": health,
        "health_byte": health_byte,
        "err_bus": err_bus,
        "health_bits": decode_health(health_byte) if health_byte is not None else [],
        "speed": speed,
        "rtc": rtc_val,
        "rtc_delta": (host_now - rtc_val) if (host_now is not None and rtc_val is not None) else None,
        "paused": paused,
        "pio_raw": pio_raw,
        "pio_text": pio_text,
        "latches": latches,
        "pins": pins,
        "temps": temps,
        "map_present": (m is not None),
        "bridge": read_bridge_info(),
    }

def status_cached():
    global _STATUS_CACHE
    now = time.time()
    with _STATUS_LOCK:
        ts, cached = _STATUS_CACHE
        if cached is not None and (now - ts) < 0.5:
            return cached
    data = status()
    with _STATUS_LOCK:
        _STATUS_CACHE = (time.time(), data)
    return data

def system_info():
    global _SYS_CACHE
    now = time.time()
    with _SYS_LOCK:
        ts, cached = _SYS_CACHE
        if cached is not None and (now - ts) < 10.0:
            return cached
    import platform
    import subprocess
    def svc(name):
        try:
            r = subprocess.run(["systemctl", "is-active", name],
                               capture_output=True, text=True, timeout=5)
            return r.stdout.strip()
        except Exception:
            return "unknown"
    try:
        fu = subprocess.run(["systemctl", "--failed", "--no-legend"],
                            capture_output=True, text=True, timeout=5)
        failed = len([l for l in fu.stdout.splitlines() if l.strip()])
    except Exception:
        failed = 0
    cf = read_file("/sys/bus/i2c/devices/i2c-%d/of_node/clock-frequency" % BUS)
    overlay = read_text("/boot/armbianEnv.txt")
    m = re.search(r"user_overlays=([^\s\n]+)", overlay or "")
    data = {
        "hostname": socket.gethostname(),
        "kernel": platform.release(),
        "uptime": read_text("/proc/uptime"),
        "overlay": overlay,
        "overlay_name": m.group(1) if m else None,
        "clock_frequency": list(cf) if cf else None,
        "services": {
            "at32f421-w1": svc("at32f421-w1.service"),
            "1wirefs": svc("1wirefs.service"),
        },
        "failed_units": failed,
        "bridge": read_bridge_info(),
        "raw_dev": RAW_DEV,
    }
    with _SYS_LOCK:
        _SYS_CACHE = (time.time(), data)
    return data

HEALTH_BITS = [
    (0x01, "BUSERR"),
    (0x02, "ARLOST"),
    (0x04, "OUF"),
    (0x08, "SDA_STUCK"),
    (0x10, "RECOVERED"),
    (0x20, "RECOVERY_FAILED"),
    (0x40, "WDT_RESET"),
    (0x80, "SW_RESET"),
]

def decode_health(b):
    return [name for bit, name in HEALTH_BITS if b & bit]

REG_NAMES = {
    0x00: "MAGIC", 0x01: "VERSION", 0x02: "FLAGS", 0x03: "DEVICES",
    0x04: "DS18B20", 0x05: "ERROR", 0x06: "CYCLE_L", 0x07: "CYCLE_H",
    0x08: "SEQ", 0x09: "FRAMES", 0x0D: "HEALTH", 0x0E: "ERR_BUS",
    0x0F: "SPEED", 0x40: "EEPROM", 0x48: "EEPROM_STATUS", 0x4B: "BANK",
    0x53: "RTC_UNIX", 0x60: "CMD", 0x61: "SELECTED", 0x62: "FAULT",
    0x63: "MAP_CRC_L", 0x64: "MAP_CRC_H", 0x65: "MGR",
    0x70: "SCRATCH", 0x80: "ROMS",
}

# ---- HTTP ----
class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *a):
        pass

    def _send(self, code, body, ctype="application/json"):
        data = body.encode() if isinstance(body, str) else body
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("X-Content-Type-Options", "nosniff")
        self.end_headers()
        self.wfile.write(data)

    def _json(self, code, obj):
        self._send(code, json.dumps(obj))

    def do_OPTIONS(self):
        # No CORS: the UI is same-origin and cross-origin writes are refused.
        self.send_response(204)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def _origin_ok(self):
        origin = self.headers.get("Origin")
        if not origin:
            return True
        host = self.headers.get("Host", "")
        return origin in ("http://" + host, "https://" + host)

    def do_GET(self):
        path = self.path.split("?")[0]
        if path == "/" or path == "/index.html":
            here = os.path.dirname(os.path.abspath(__file__))
            candidates = [
                os.path.join(here, "index.html"),
                "/usr/local/share/at32w1web/index.html",
                "/opt/at32w1web/index.html",
            ]
            for idx in candidates:
                try:
                    with open(idx, "rb") as f:
                        data = f.read().decode("utf-8")
                    # Inject the current DS2413 values so the tab is never
                    # blank even if JavaScript fails to run.
                    try:
                        pio_raw, pio_text = read_pio()
                        latches, pins = decode_latches(pio_raw)
                        cmd = LAST_PIO if LAST_PIO is not None else latches
                        import re
                        data = re.sub(r'id="pio2">[^<]*</div>', 'id="pio2">%s</div>' % (pio_text or pio_raw), data)
                        data = re.sub(r'id="latches2">[^<]*</div>', 'id="latches2">%s</div>' % (latches if latches is not None else "-"), data)
                        data = re.sub(r'id="pins2">[^<]*</div>', 'id="pins2">%s</div>' % (pins if pins is not None else "-"), data)
                        if cmd is not None:
                            data = re.sub(r'id="pioa" checked onchange', 'id="pioa" onchange', data)
                            data = re.sub(r'id="piob" checked onchange', 'id="piob" onchange', data)
                            if cmd & 1:
                                data = data.replace('id="pioa" onchange', 'id="pioa" checked onchange')
                            if cmd & 2:
                                data = data.replace('id="piob" onchange', 'id="piob" checked onchange')
                            data = re.sub(r'id="pioa-state">[^<]*</span>',
                                          'id="pioa-state">%s</span>' % ('ON' if cmd & 1 else 'OFF'), data)
                            data = re.sub(r'id="piob-state">[^<]*</span>',
                                          'id="piob-state">%s</span>' % ('ON' if cmd & 2 else 'OFF'), data)
                            data = re.sub(r'id="pio-cmd">[^<]*</div>',
                                          'id="pio-cmd">PIOA=%s PIOB=%s</div>' % ('ON' if cmd & 1 else 'OFF', 'ON' if cmd & 2 else 'OFF'), data)
                            data = data.replace('<tr data-latch="%d"' % cmd,
                                                '<tr class="current" data-latch="%d"' % cmd)
                    except Exception:
                        pass
                    data = data.encode("utf-8")
                    self.send_response(200)
                    self.send_header("Content-Type", "text/html; charset=utf-8")
                    self.send_header("Cache-Control", "no-cache, no-store, must-revalidate")
                    self.send_header("Pragma", "no-cache")
                    self.send_header("Expires", "0")
                    self.send_header("Content-Length", str(len(data)))
                    self.end_headers()
                    self.wfile.write(data)
                    return
                except OSError:
                    continue
            self._send(404, "index.html missing", "text/plain")
            return
        if path == "/api/status":
            self._json(200, status_cached()); return
        if path == "/api/map":
            m = read_map()
            if m is None:
                self._json(503, {"error": "map unavailable"}); return
            fields = [{"off": i, "name": REG_NAMES.get(i), "value": m[i]} for i in range(MAP_SIZE)]
            self._json(200, {"data": list(m), "fields": fields}); return
        if path == "/api/mailbox":
            if not snapshot_mode():
                self._json(503, {"error": "not available in w1-master mode"}); return
            b = read_mailbox()
            if b is None:
                self._json(503, {"error": "mailbox unavailable"}); return
            self._json(200, {"data": list(b)}); return
        if path == "/api/eeprom":
            if not snapshot_mode():
                self._json(503, {"error": "not available in w1-master mode"}); return
            b = read_eeprom()
            if b is None:
                self._json(503, {"error": "eeprom unavailable"}); return
            import hashlib
            self._json(200, {"data": list(b), "md5": hashlib.md5(b).hexdigest()}); return
        if path == "/api/ds18b20":
            if not snapshot_mode():
                self._json(503, {"error": "not available in w1-master mode"}); return
            self._json(200, ds18b20_snapshot()); return
        if path == "/api/pio":
            if not snapshot_mode():
                self._json(503, {"error": "not available in w1-master mode"}); return
            raw, text = read_pio()
            latches, pins = decode_latches(raw)
            self._json(200, {"raw": raw, "text": text, "latches": latches, "pins": pins}); return
        if path == "/api/diag":
            m = read_map()
            if m is None:
                self._json(503, {"error": "map unavailable"}); return
            keys = ["gate", "gate_pos", "start", "bus", "early_nack", "early_nack_pos",
                    "abort", "abort_pos", "nack_pos", "ow_state", "ow_reprog", "ow_phase", "mgr"]
            vals = [m[0x49], m[0x4A], m[0x4C], m[0x4D], m[0x4E], m[0x4F],
                    m[0x50], m[0x51], m[0x52], m[0x5C], m[0x5D], m[0x5E], m[0x5F]]
            self._json(200, {"keys": keys, "values": vals,
                             "max_step": m[0x79] | (m[0x7A] << 8),
                             "eep_poll": m[0x7F],
                             "health": m[0x0D], "err_bus": m[0x0E]}); return
        if path == "/api/events":
            m = read_map()
            if m is None:
                self._json(503, {"error": "map unavailable"}); return
            self._json(200, {
                "log_window": list(m[0x59:0x5C]),
                "cycle": m[0x06] | (m[0x07] << 8),
                "seq": m[0x08],
                "frames": m[0x09] | (m[0x0A] << 8) | (m[0x0B] << 16) | (m[0x0C] << 24),
                "error": m[0x05],
            }); return
        if path == "/api/system":
            self._json(200, system_info()); return
        if path == "/api/dmesg":
            try:
                import subprocess
                out = subprocess.run(["dmesg", "--tail", "40"], capture_output=True, text=True, timeout=5)
                self._json(200, {"text": out.stdout})
            except Exception as e:
                self._json(500, {"error": str(e)}); return
            return
        if path == "/api/stream":
            if not _STREAM_SEM.acquire(blocking=False):
                self._json(503, {"error": "too many streams"}); return
            try:
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.send_header("Cache-Control", "no-cache")
                self.send_header("Connection", "keep-alive")
                self.end_headers()
                self.connection.settimeout(5.0)
                while True:
                    payload = json.dumps(status_cached())
                    self.wfile.write(("data: " + payload + "\n\n").encode())
                    self.wfile.flush()
                    time.sleep(1.0)
            except (BrokenPipeError, ConnectionResetError, socket.timeout, OSError):
                pass
            finally:
                _STREAM_SEM.release()
            return
        self._send(404, '{"error":"not found"}')

    def do_POST(self):
        if not self._origin_ok():
            self._send(403, '{"error":"cross-origin write refused"}'); return
        path = self.path.split("?")[0]
        try:
            n = int(self.headers.get("Content-Length", 0))
            body = json.loads(self.rfile.read(n)) if n else {}
            if not isinstance(body, dict):
                raise ValueError("body must be a JSON object")
            self._post(path, body)
        except (ValueError, TypeError, KeyError) as exc:
            self._json(400, {"error": str(exc)})
        except Exception as exc:  # noqa: BLE001
            self._json(500, {"error": str(exc)})

    def _post(self, path, body):
        global _STATUS_CACHE

        def need(bit):
            if has_cap(bit):
                return True
            self._json(501, {"error": "not supported by this bridge"})
            return False

        def need_snapshot():
            if snapshot_mode():
                return True
            self._json(503, {"error": "not available in w1-master mode"})
            return False

        def num(key, lo, hi, default=None):
            if key not in body:
                if default is not None:
                    return default
                raise ValueError("missing " + key)
            v = int(body[key])
            if v < lo or v > hi:
                raise ValueError("%s out of range %d..%d" % (key, lo, hi))
            return v

        if path == "/api/speed":
            v = num("value", 100, 400)
            if v not in (100, 400):
                raise ValueError("speed must be 100 or 400")
            if v == 400 and not need(CAP_400K):
                return
            with open(os.path.join(BRIDGE, "speed"), "w") as f:
                f.write("1" if v == 400 else "0")
            self._json(200, {"ok": True, "speed": v}); return
        if path == "/api/rtc":
            v = num("value", 0, 0xFFFFFFFF)
            if not need(CAP_RTC):
                return
            with open(os.path.join(BRIDGE, "rtc"), "w") as f:
                f.write(str(v))
            self._json(200, {"ok": True}); return
        if path == "/api/rescan":
            if not need(CAP_SEARCH) or not need_snapshot():
                return
            with open(os.path.join(BRIDGE, "rescan"), "w") as f:
                f.write("1")
            self._json(200, {"ok": True}); return
        if path == "/api/reset":
            with open(os.path.join(BRIDGE, "reset"), "w") as f:
                f.write("1")
            self._json(200, {"ok": True}); return
        if path == "/api/clear":
            if not need_snapshot():
                return
            with open(os.path.join(BRIDGE, "clear"), "w") as f:
                f.write("1")
            self._json(200, {"ok": True}); return
        if path == "/api/pio":
            v = num("value", 0, 3)
            if not need(CAP_PIO) or not need_snapshot():
                return
            ioctl_ds2413_write(v)
            global LAST_PIO
            LAST_PIO = v
            _STATUS_CACHE = (0.0, None)
            self._json(200, {"ok": True}); return
        if path == "/api/ds18b20/refresh":
            if not need(CAP_RAW_MAILBOX) or not need_snapshot():
                return
            self._json(200, ds18b20_snapshot()); return
        if path == "/api/ds18b20/write":
            rom_hex = str(body.get("rom", "")).replace("-", "").replace(":", "")
            if len(rom_hex) != 16:
                self._json(400, {"error": "bad rom"}); return
            try:
                rom = bytes.fromhex(rom_hex)
            except ValueError:
                self._json(400, {"error": "bad rom"}); return
            if rom[0] != FAMILY_DS18B20:
                self._json(400, {"error": "not a DS18B20"}); return
            if not need(CAP_RAW_MAILBOX) or not need_snapshot():
                return
            try:
                th = int(body.get("th"))
                tl = int(body.get("tl"))
                config = int(body.get("config"))
            except (TypeError, ValueError):
                self._json(400, {"error": "bad th/tl/config"}); return
            if not (-128 <= th <= 127 and -128 <= tl <= 127 and 0 <= config <= 255):
                self._json(400, {"error": "out of range"}); return
            save = bool(body.get("save", False))
            thb = th & 0xFF
            tlb = tl & 0xFF
            # Write Scratchpad (0x4E) into RAM.
            try:
                r = ioctl_raw(0, [0x55] + list(rom) + [0x4E, thb, tlb, config], 0, 0)
            except OSError as e:
                self._json(503, {"error": "write failed: %s" % e}); return
            if r.get("status") != 0:
                self._json(503, {"error": "write status 0x%02x" % r.get("status", 0)}); return
            if save:
                # Copy Scratchpad (0x48) to EEPROM with strong pullup.
                try:
                    r = ioctl_raw(0, [0x55] + list(rom) + [0x48], 0, 15)
                except OSError as e:
                    self._json(503, {"error": "copy failed: %s" % e}); return
                if r.get("status") != 0:
                    self._json(503, {"error": "copy status 0x%02x" % r.get("status", 0)}); return
            # Re-read to verify.
            r = ioctl_raw(0, [0x55] + list(rom) + [0xBE], 9, 0)
            sp = None
            if r.get("status") == 0 and len(r.get("rx", [])) == 9:
                sp = decode_scratchpad(bytes(r["rx"]))
            self._json(200, {"ok": True, "saved": save, "scratch": sp}); return
        if path == "/api/eeprom/write":
            block = num("block", 0, 15)
            data = body.get("data", [])
            if not isinstance(data, list) or len(data) != 8:
                raise ValueError("data must be a list of 8 bytes")
            if not need(CAP_EEPROM_WRITE) or not need_snapshot():
                return
            write_eeprom(block, [int(x) & 0xFF for x in data])
            _STATUS_CACHE = (0.0, None)
            self._json(200, {"ok": True}); return
        if path == "/api/fault":
            code = num("code", 1, 10)
            if not need(CAP_FAULT_INJECT) or not need_snapshot():
                return
            with open(os.path.join(BRIDGE, "fault"), "w") as f:
                f.write(str(code))
            _STATUS_CACHE = (0.0, None)
            self._json(200, {"ok": True}); return
        if path == "/api/raw":
            ctrl = num("ctrl", 0, 255, 0)
            rx_len = num("rx_len", 0, 32, 0)
            pullup = num("pullup_ms", 0, 10000, 0)
            tx = body.get("tx", [])
            if not isinstance(tx, list) or len(tx) > 20:
                raise ValueError("tx must be a list of at most 20 bytes")
            if not need(CAP_RAW_MAILBOX) or not need_snapshot():
                return
            r = ioctl_raw(ctrl, [int(x) & 0xFF for x in tx], rx_len, pullup)
            self._json(200, r); return
        if path == "/api/services":
            action = body.get("action")
            import subprocess
            if action == "restart-1wirefs":
                subprocess.run(["systemctl", "restart", "1wirefs.service"], timeout=30)
            elif action == "reload-module":
                subprocess.run(["systemctl", "restart", "at32f421-w1.service"], timeout=30)
            elif action == "reboot":
                subprocess.run(["reboot"], timeout=10)
            else:
                raise ValueError("unknown action")
            self._json(200, {"ok": True}); return
        self._json(404, {"error": "not found"})


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=int(os.environ.get("AT32WEB_PORT", "8080")))
    ap.add_argument("--bind", default=os.environ.get("AT32WEB_BIND", "0.0.0.0"))
    ap.add_argument("--bus", type=int, default=int(os.environ.get("AT32WEB_BUS", "3")))
    ap.add_argument("--addr", type=int, default=int(os.environ.get("AT32WEB_ADDR", "0x42"), 0))
    ap.add_argument("--raw-dev", default=os.environ.get("AT32WEB_RAW"))
    args = ap.parse_args()
    os.environ["AT32WEB_BUS"] = str(args.bus)
    os.environ["AT32WEB_ADDR"] = hex(args.addr)
    if args.raw_dev:
        os.environ["AT32WEB_RAW"] = args.raw_dev
    global BRIDGE, BUS, ADDR, RAW_DEV
    BRIDGE = "/sys/bus/i2c/devices/%d-%04x" % (args.bus, args.addr)
    BUS = args.bus
    ADDR = args.addr
    RAW_DEV = discover_raw_dev(BRIDGE)

    httpd = http.server.ThreadingHTTPServer((args.bind, args.port), Handler)
    print("at32w1web listening on %s:%d" % (args.bind, args.port), flush=True)
    port2 = int(os.environ.get("AT32WEB_PORT2", "8090"))
    if port2 and port2 != args.port:
        try:
            httpd2 = http.server.ThreadingHTTPServer((args.bind, port2), Handler)
            threading.Thread(target=httpd2.serve_forever, daemon=True).start()
            print("at32w1web also listening on %s:%d" % (args.bind, port2), flush=True)
        except OSError as exc:
            print("secondary port %d unavailable: %s" % (port2, exc), flush=True)
    httpd.serve_forever()

if __name__ == "__main__":
    main()