"""Host-side reference helpers for the AT32F421 protocol tests.

These helpers are intentionally small and dependency-free.  They mirror the
bank-2 layout and the driver's integer arithmetic so the tests can build
frames and catch accidental changes without touching the bench.
"""
import pathlib
import re

ROOT = pathlib.Path(__file__).resolve().parents[2]
REGS_H = ROOT / "protocol" / "at32f421_regs.h"


def header_text():
    return REGS_H.read_text()


def _raw_defines(text):
    defs = {}
    for line in text.splitlines():
        m = re.match(r"#define\s+([A-Za-z_]\w*)\s+(.+)$", line)
        if not m:
            continue
        expr = re.sub(r"/\*.*?\*/", "", m.group(2)).strip()
        expr = re.sub(r"//.*$", "", expr).strip()
        defs[m.group(1)] = expr
    return defs


def _build_macros():
    defs = _raw_defines(header_text())
    resolved = {}

    def value(name, stack=()):
        if name in resolved:
            return resolved[name]
        if name in stack:
            raise ValueError("recursive macro: %s" % name)
        expr = defs[name]

        def repl(m):
            ident = m.group(0)
            if ident in defs:
                return str(value(ident, stack + (name,)))
            return ident

        expr = re.sub(r"\b[A-Za-z_]\w*\b", repl, expr)
        expr = re.sub(r"\b(0[xX][0-9a-fA-F]+|\d+)[uUlL]+\b", r"\1", expr)
        result = int(eval(expr, {"__builtins__": {}}, {}))
        resolved[name] = result
        return result

    return value


_MACROS = None


def macro_value(name):
    """Return a numeric #define, resolving references to other macros."""
    global _MACROS
    if _MACROS is None:
        _MACROS = _build_macros()
    return _MACROS(name)


def crc16_ccitt_plain(data):
    """CRC-16/CCITT-FALSE, as used for the bank-2 payload."""
    crc = 0xFFFF
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 \
                else (crc << 1) & 0xFFFF
    return crc


def temp_mc(raw):
    """Convert a DS18B20 temperature register to milli-degrees.

    The driver uses C integer division, which truncates toward zero.  Python's
    ``//`` floors, so the sign is handled explicitly here.
    """
    if raw == 0x8000 or raw == -0x8000:
        return None
    if raw < 0:
        return -((-raw * 1000) // 16)
    return (raw * 1000) // 16


def encode_scratchpad(temp_raw, th, tl, config, crc8):
    """Build a 9-byte DS18B20 scratchpad with a valid CRC8."""
    body = bytearray(8)
    body[0:2] = int(temp_raw).to_bytes(2, "little", signed=True)
    body[2] = th & 0xFF
    body[3] = tl & 0xFF
    body[4] = config & 0xFF
    body[5] = 0xFF
    body[6] = 0x1F
    body[7] = 0x0C
    return bytes(body) + bytes([crc8(body)])


def build_bank2(scratchpads, valid=0, cycle=0):
    """Build a full bank-2 frame: 144 payload + CRC + valid + cycle."""
    if len(scratchpads) != 16:
        raise ValueError("need exactly 16 scratchpads")
    body = b"".join(scratchpads)
    if len(body) != 144:
        raise ValueError("scratchpad payload must be 144 bytes")
    return (body +
            crc16_ccitt_plain(body).to_bytes(2, "little") +
            int(valid).to_bytes(2, "little") +
            int(cycle).to_bytes(2, "little"))


def parse_bank2(frame):
    """Validate and split a bank-2 frame.

    Returns ``(payload, valid_bitmap, cycle)`` or raises ``ValueError`` when
    the size or CRC is wrong.
    """
    if len(frame) != 150:
        raise ValueError("bank-2 frame must be 150 bytes")
    payload = frame[:144]
    stored = int.from_bytes(frame[144:146], "little")
    if crc16_ccitt_plain(payload) != stored:
        raise ValueError("bank-2 CRC mismatch")
    valid = int.from_bytes(frame[146:148], "little")
    cycle = int.from_bytes(frame[148:150], "little")
    return payload, valid, cycle


def ds18b20_roms(map_bytes):
    """Return the DS18B20 ROMs in channel order, as the driver maps them."""
    count = min(map_bytes[0x04], 16)
    roms = []
    for slot in range(16):
        off = 0x80 + 8 * slot
        rom = map_bytes[off:off + 8]
        if len(rom) < 8:
            break
        if rom[0] == 0x28:
            roms.append(rom)
    return roms[:count]
