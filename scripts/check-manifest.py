#!/usr/bin/env python3
"""Validate the Linux protocol mirrors against the canonical firmware manifest.

The firmware owns the wire contract.  It publishes
protocol/at32f421_manifest.json and protocol/at32f421_regs.h, which this
repository vendors byte for byte.  This script checks that:

  * every register/mailbox/status/command/family constant in the Linux header
    matches the manifest (including the aliases where firmware and Linux use
    different names);
  * the map CRC-skip set in the driver and the HIL matches the manifest;
  * the ctypes mirrors in the web daemon and the HIL match the ioctl header.

Run it from the repository root or through ``make protocol``.
"""

import argparse
import importlib.util
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
MANIFEST = ROOT / "protocol" / "at32f421_manifest.json"
REGS = ROOT / "protocol" / "at32f421_regs.h"
DECODE = ROOT / "protocol" / "at32f421_decode.h"
VECTORS_JSON = ROOT / "protocol" / "at32f421_vectors.json"
VECTORS_H = ROOT / "protocol" / "at32f421_vectors.h"
IOCTL = ROOT / "protocol" / "at32f421_ioctl.h"
HIL = ROOT / "tests" / "hil" / "hil.py"
WEB = ROOT / "web" / "at32w1web.py"
KERNEL = ROOT / "kernel" / "at32f421_w1.c"
FUSE = ROOT / "fuse" / "src" / "1wirefs.c"

sys.path.insert(0, str(ROOT / "tests" / "host"))
import at32_ref  # noqa: E402


# Firmware and Linux use different names for the same structural constants.
# Everything else is checked by its own name.
ALIASES = {
    "AT32_I2C_ADDR": "I2C_ADDR7",
    "AT32_MAP_VERSION": "BRIDGE_MAP_VERSION",
    "AT32_MAP_SIZE": "REG_MAP_SIZE",
    "AT32_DEV_MAX": "DEV_MAX",
    "AT32_BANK_MAP": "REG_BANK_MAP",
    "AT32_BANK_RAW": "REG_BANK_RAW",
    "AT32_BANK_SCRATCH": "REG_BANK_SCRATCH",
    "AT32_SCRATCH_STRIDE": "REG_SCRATCH_STRIDE",
    "AT32_SCRATCH_BANK_SIZE": "REG_SCRATCH_BANK_SIZE",
    "AT32_SCRATCH_BANK_CRC_L": "REG_SCRATCH_BANK_CRC_L",
    "AT32_SCRATCH_BANK_CRC_H": "REG_SCRATCH_BANK_CRC_H",
    "AT32_SCRATCH_BANK_VALID_L": "REG_SCRATCH_BANK_VALID_L",
    "AT32_SCRATCH_BANK_VALID_H": "REG_SCRATCH_BANK_VALID_H",
    "AT32_SCRATCH_BANK_CYCLE_L": "REG_SCRATCH_BANK_CYCLE_L",
    "AT32_SCRATCH_BANK_CYCLE_H": "REG_SCRATCH_BANK_CYCLE_H",
    "AT32_SCRATCH_BANK_TOTAL": "REG_SCRATCH_BANK_TOTAL",
    "AT32_FAMILY_DS18B20": "OW_FAMILY_DS18B20",
    "AT32_FAMILY_DS2431": "OW_FAMILY_DS2431",
    "AT32_FAMILY_DS2413": "OW_FAMILY_DS2413",
}

CHECK_PREFIXES = ("REG_", "MB_", "FLAG_", "HEALTH_", "CMD_", "EVENT_",
                  "FAULT_", "OW_", "AT32_")
CHECK_NAMES = {"BRIDGE_MAP_VERSION", "DEV_MAX", "I2C_ADDR7"}
DEFINE_RE = re.compile(r"^\s*#\s*define\s+([A-Za-z_]\w*)", re.M)
RETURN_RE = re.compile(r"\breturn\b(.*?);", re.S)


def load_manifest(path=MANIFEST):
    with Path(path).open(encoding="utf-8") as fh:
        return json.load(fh)


def manifest_bytes(path=MANIFEST):
    return Path(path).read_bytes()


def _linux_define_names(text):
    return set(DEFINE_RE.findall(text))


def check_header(manifest):
    """Compare every protocol constant in the Linux header with the manifest."""
    constants = manifest["constants"]
    text = REGS.read_text(encoding="utf-8")
    errors = []
    checked = 0
    for name in sorted(_linux_define_names(text)):
        if (name not in ALIASES and name not in CHECK_NAMES and
                not name.startswith(CHECK_PREFIXES)):
            continue
        canonical = ALIASES.get(name, name)
        checked += 1
        if canonical not in constants:
            errors.append("Linux %s: %s missing from the manifest"
                          % (name, canonical))
            continue
        try:
            value = at32_ref.macro_value(name)
        except Exception as exc:  # noqa: BLE001 - report, do not crash
            errors.append("Linux %s: cannot resolve (%s)" % (name, exc))
            continue
        if value != constants[canonical]:
            errors.append("Linux %s=%d, manifest %s=%d"
                          % (name, value, canonical, constants[canonical]))
    if checked < 50:
        errors.append("unexpectedly few constants checked: %d" % checked)
    return errors


def _manifest_skip_set(manifest):
    skipped = set()
    for low, high in manifest["map_crc_skip"]:
        skipped.update(range(low, high + 1))
    return skipped


def _c_skip_set(text, funcname):
    match = RETURN_RE.search(text, text.index(funcname))
    if not match:
        raise ValueError("%s: return expression not found" % funcname)
    expr = match.group(1)
    expr = expr.replace("&&", " and ").replace("||", " or ")
    expr = re.sub(r"(?<![=!<>])!(?!=)", " not ", expr)

    def repl(ident):
        try:
            return str(at32_ref.macro_value(ident.group(0)))
        except Exception:  # noqa: BLE001 - identifiers like i stay
            return ident.group(0)

    expr = re.sub(r"\b[A-Za-z_]\w*\b", repl, expr)
    expr = re.sub(r"\b(0[xX][0-9a-fA-F]+|\d+)[uUlL]+\b", r"\1", expr)
    expr = " ".join(expr.split())
    return {i for i in range(256) if eval(expr, {"__builtins__": {}}, {"i": i})}


def _import_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check_crc_skip(manifest):
    """The driver and HIL map CRC-skip sets must equal the manifest."""
    expected = _manifest_skip_set(manifest)
    errors = []

    driver = _c_skip_set(REGS.read_text(encoding="utf-8"), "at32_map_crc_skip")
    if driver != expected:
        errors.append("driver at32_map_crc_skip differs: %s"
                      % _format_bytes(driver ^ expected))

    hil = _import_module("hil_crc", HIL)
    hil_skip = {i for i in range(256) if hil.map_crc_skip(i)}
    if hil_skip != expected:
        errors.append("HIL map_crc_skip differs: %s"
                      % _format_bytes(hil_skip ^ expected))
    return errors


def _format_bytes(values):
    return " ".join("0x%02x" % v for v in sorted(values))


CTYPE_SIZE = {
    "__u8": 1, "__s8": 1,
    "__u16": 2, "__s16": 2,
    "__u32": 4, "__s32": 4,
    "__u64": 8, "__s64": 8,
}
IOCTL_DIR = {"_IO": 0, "_IOW": 1, "_IOR": 2, "_IOWR": 3}
IOCTL_RE = re.compile(
    r"#\s*define\s+(AT32_IOC_\w+)\s+(_IO[A-Z]*)\s*\(\s*AT32_IOC_MAGIC\s*,"
    r"\s*(\d+)\s*,\s*([^)]+)\)")
MAGIC_RE = re.compile(r"#\s*define\s+AT32_IOC_MAGIC\s+'(\w)'")
STRUCT_RE = re.compile(r"struct\s+(\w+)\s*\{(.*?)\};", re.S)
FIELD_RE = re.compile(r"(.+?)\s+([A-Za-z_]\w*)(?:\s*\[\s*(\d+)\s*\])?$")


def _strip_comments(text):
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return re.sub(r"//.*$", "", text, flags=re.M)


def _align(value, alignment):
    return (value + alignment - 1) // alignment * alignment


def parse_ioctl_header(path=IOCTL):
    text = _strip_comments(Path(path).read_text(encoding="utf-8"))
    structs = {}
    for match in STRUCT_RE.finditer(text):
        name, body = match.group(1), match.group(2)
        fields = []
        offset = 0
        max_align = 1
        for decl in body.split(";"):
            decl = decl.strip()
            if not decl:
                continue
            field = FIELD_RE.match(decl)
            if field is None:
                raise ValueError("cannot parse %s field: %s" % (name, decl))
            ctype = field.group(1).strip()
            if ctype not in CTYPE_SIZE:
                raise ValueError("unknown type %s in %s" % (ctype, name))
            size = CTYPE_SIZE[ctype]
            count = int(field.group(3)) if field.group(3) else 1
            offset = _align(offset, size)
            fields.append({
                "name": field.group(2),
                "offset": offset,
                "size": size * count,
                "type": ctype,
                "count": count,
            })
            offset += size * count
            max_align = max(max_align, size)
        structs[name] = {
            "size": _align(offset, max_align),
            "align": max_align,
            "fields": fields,
        }

    magic_match = MAGIC_RE.search(text)
    if magic_match is None:
        raise ValueError("AT32_IOC_MAGIC not found")
    magic = ord(magic_match.group(1))

    ioctls = {}
    for match in IOCTL_RE.finditer(text):
        name, operation, number, arg = match.groups()
        arg = arg.strip()
        if arg.startswith("struct "):
            size = structs[arg.split()[1]]["size"]
        elif arg in CTYPE_SIZE:
            size = CTYPE_SIZE[arg]
        else:
            raise ValueError("unknown ioctl argument %s" % arg)
        ioctls[name] = (IOCTL_DIR[operation] << 30) | (size << 16) | \
            (magic << 8) | int(number)
    return structs, ioctls


def ctypes_layout(cls):
    fields = []
    import ctypes
    for name, ctype in cls._fields_:
        descriptor = getattr(cls, name)
        if issubclass(ctype, ctypes.Array):
            size = ctypes.sizeof(ctype._type_) * ctype._length_
        else:
            size = ctypes.sizeof(ctype)
        fields.append((name, descriptor.offset, size))
    return ctypes.sizeof(cls), fields


def _compare_struct(label, cls, expected):
    errors = []
    size, fields = ctypes_layout(cls)
    if size != expected["size"]:
        errors.append("%s size=%d, ioctl header=%d"
                      % (label, size, expected["size"]))
    want = [(f["name"], f["offset"], f["size"]) for f in expected["fields"]]
    if fields != want:
        errors.append("%s layout=%r, ioctl header=%r" % (label, fields, want))
    return errors


def _compare_ioctls(label, module, expected, pairs):
    errors = []
    for attribute, name in pairs:
        want = expected[name]
        got = getattr(module, attribute)
        if got != want:
            errors.append("%s %s=0x%08x, ioctl header %s=0x%08x"
                          % (label, attribute, got, name, want))
    return errors


def check_ioctl(_manifest):
    """ctypes mirrors in web and HIL must match protocol/at32f421_ioctl.h."""
    structs, ioctls = parse_ioctl_header()
    web = _import_module("web_abi", WEB)
    hil = _import_module("hil_abi", HIL)

    errors = []
    errors += _compare_struct("web.RawReq", web.RawReq, structs["at32_raw_req"])
    errors += _compare_struct("web.WinReq", web.WinReq,
                              structs["at32_ds2431_window"])
    errors += _compare_struct("web.Ds2431Req", web.Ds2431Req,
                              structs["at32_ds2431_req"])
    errors += _compare_struct("HIL RawReq", hil.RawReq, structs["at32_raw_req"])
    errors += _compare_struct("HIL WinReq", hil.WinReq,
                              structs["at32_ds2431_window"])
    errors += _compare_struct("HIL Ds2431Req", hil.Ds2431Req,
                              structs["at32_ds2431_req"])

    errors += _compare_ioctls("web", web, ioctls, (
        ("IOC_RAW_XFER", "AT32_IOC_RAW_XFER"),
        ("IOC_DS2431_READ", "AT32_IOC_DS2431_READ"),
        ("IOC_DS2431_WRITE", "AT32_IOC_DS2431_WRITE"),
        ("IOC_DS2413_READ", "AT32_IOC_DS2413_READ"),
        ("IOC_DS2413_WRITE", "AT32_IOC_DS2413_WRITE"),
        ("IOC_DS2431_WINDOW", "AT32_IOC_DS2431_WINDOW")))
    errors += _compare_ioctls("HIL", hil, ioctls, (
        ("AT32_IOC_RAW_XFER", "AT32_IOC_RAW_XFER"),
        ("AT32_IOC_DS2431_READ", "AT32_IOC_DS2431_READ"),
        ("AT32_IOC_DS2431_WRITE", "AT32_IOC_DS2431_WRITE"),
        ("AT32_IOC_DS2413_READ", "AT32_IOC_DS2413_READ"),
        ("AT32_IOC_DS2413_WRITE", "AT32_IOC_DS2413_WRITE"),
        ("AT32_IOC_DS2431_WINDOW", "AT32_IOC_DS2431_WINDOW")))
    return errors


def check_web_constants(manifest):
    """The web daemon's local sizes and family codes are part of the contract."""
    constants = manifest["constants"]
    web = _import_module("web_constants", WEB)
    expected = {
        "MAP_SIZE": constants["REG_MAP_SIZE"],
        "MAILBOX_SIZE": constants["REG_RAW_MB_SIZE"],
        "FAMILY_DS18B20": constants["OW_FAMILY_DS18B20"],
        "FAMILY_DS2431": constants["OW_FAMILY_DS2431"],
        "FAMILY_DS2413": constants["OW_FAMILY_DS2413"],
    }
    errors = []
    for name, want in expected.items():
        got = getattr(web, name)
        if got != want:
            errors.append("web %s=%r, manifest=%r" % (name, got, want))
    return errors


def check_magic_value(manifest):
    """Host code must use REG_MAGIC_VALUE, not a bare 0x5A literal."""
    want = manifest["constants"]["REG_MAGIC_VALUE"]
    errors = []
    if want != 0x5A:
        errors.append("manifest REG_MAGIC_VALUE=%#x, expected 0x5a" % want)
    for path in (KERNEL, FUSE, HIL):
        text = path.read_text(encoding="utf-8")
        label = path.relative_to(ROOT)
        if "REG_MAGIC_VALUE" not in text:
            errors.append("%s does not use REG_MAGIC_VALUE" % label)
        for num, line in enumerate(text.splitlines(), 1):
            if ("REG_MAGIC" in line or "hdr[0]" in line) and \
                    re.search(r"0x5[aA]\b", line):
                errors.append("%s:%d hardcodes the magic byte" % (label, num))
    return errors


def check_firmware(manifest_path, firmware_dir):
    """The vendored manifest and header must match the firmware's copies."""
    firmware = Path(firmware_dir) / "protocol"
    errors = []
    for name, local in (
            ("at32f421_manifest.json", Path(manifest_path)),
            ("at32f421_regs.h", REGS),
            ("at32f421_decode.h", DECODE),
            ("at32f421_vectors.json", VECTORS_JSON),
            ("at32f421_vectors.h", VECTORS_H),
            ("README.md", ROOT / "protocol" / "README.md")):
        remote = firmware / name
        if not remote.exists():
            errors.append("firmware protocol file not found: %s" % remote)
        elif local.read_bytes() != remote.read_bytes():
            errors.append("%s differs from %s" % (local, remote))
    return errors


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--manifest", type=Path, default=MANIFEST)
    parser.add_argument("--firmware", type=Path,
                        help="firmware checkout; compare the vendored manifest")
    args = parser.parse_args()

    manifest = load_manifest(args.manifest)
    errors = []
    errors += check_header(manifest)
    errors += check_crc_skip(manifest)
    errors += check_ioctl(manifest)
    errors += check_web_constants(manifest)
    errors += check_magic_value(manifest)
    if args.firmware is not None:
        errors += check_firmware(args.manifest, args.firmware)

    if errors:
        print("\n".join(errors), file=sys.stderr)
        return 1
    print("protocol manifest: header, CRC skip, ioctl, magic and web mirrors match")
    return 0


if __name__ == "__main__":
    sys.exit(main())
