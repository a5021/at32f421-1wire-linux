#!/usr/bin/env python3
"""Verify that the three CRC-skip definitions agree byte for byte.

The published-map CRC skips a fixed set of bytes.  The same set exists in
three places:

  * the driver      (protocol/at32f421_regs.h, at32_map_crc_skip)
  * the firmware    (src/map_crc_skip.h, map_crc_skip)
  * the HIL tests   (tests/hil/hil.py, map_crc_skip)

If they drift, the host rejects otherwise valid maps.  This script evaluates
all three for every byte 0..255 and fails on any difference.
"""
import argparse
import importlib.util
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DRIVER_HEADER = ROOT / "protocol" / "at32f421_regs.h"
HIL_PATH = ROOT / "tests" / "hil" / "hil.py"

DEFINE = re.compile(r"^\s*#\s*define\s+([A-Z][A-Z0-9_]*)\s+"
                    r"(0x[0-9A-Fa-f]+|[0-9]+)[uUlL]*\b")


def parse_defines(path):
    out = {}
    for line in Path(path).read_text().splitlines():
        m = DEFINE.match(line)
        if m:
            out[m.group(1)] = int(m.group(2), 0)
    return out


def return_expression(path, funcname):
    text = Path(path).read_text()
    start = text.index(funcname)
    ret = text.index("return", start)
    depth = 0
    end = ret
    for i in range(ret, len(text)):
        c = text[i]
        if c == "(":
            depth += 1
        elif c == ")":
            depth -= 1
        elif c == ";" and depth == 0:
            end = i
            break
    return text[ret + len("return"):end]


def to_python(expr, defines):
    expr = expr.replace("&&", " and ").replace("||", " or ").replace("!", " not ")
    expr = re.sub(r"\b([A-Z][A-Z0-9_]+)\b",
                  lambda m: hex(defines[m.group(1)]) if m.group(1) in defines else m.group(1),
                  expr)
    expr = re.sub(r"\b(0x[0-9A-Fa-f]+|\d+)[uUlL]\b", r"\1", expr)
    return " ".join(expr.split())


def c_skip(header, source, funcname):
    defines = parse_defines(header)
    expr = to_python(return_expression(source, funcname), defines)
    return [bool(eval(expr, {"i": i})) for i in range(256)]


def hil_skip():
    spec = importlib.util.spec_from_file_location("hil_crc", HIL_PATH)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return [bool(mod.map_crc_skip(i)) for i in range(256)]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--firmware", default=str(ROOT.parent / "at32f421-1wire-raw"))
    args = ap.parse_args()
    fw = Path(args.firmware)
    if not (fw / "src" / "manager.h").exists():
        alt = ROOT.parent / "at32f421-1wire"
        if (alt / "src" / "manager.h").exists():
            fw = alt
        else:
            print("firmware checkout not found; skipping", file=sys.stderr)
            return 0

    driver = c_skip(DRIVER_HEADER, DRIVER_HEADER, "at32_map_crc_skip")
    firmware = c_skip(fw / "src" / "manager.h", fw / "src" / "map_crc_skip.h",
                      "map_crc_skip")
    hil = hil_skip()

    bad = []
    for i in range(256):
        if not (driver[i] == firmware[i] == hil[i]):
            bad.append(i)
    if bad:
        print("CRC-skip mismatch at bytes: %s" % " ".join("0x%02x" % b for b in bad),
              file=sys.stderr)
        return 1
    print("CRC-skip sets agree for all 256 bytes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
