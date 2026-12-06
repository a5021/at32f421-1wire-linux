#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compare the driver protocol constants with the firmware manager.h."""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_FW = ROOT.parent / "at32f421-1wire-raw" / "src" / "manager.h"
if not DEFAULT_FW.exists():
    DEFAULT_FW = ROOT.parent / "at32f421-1wire" / "src" / "manager.h"
DEFAULT_DRV = ROOT / "protocol" / "at32f421_regs.h"

DEFINE = re.compile(r"^\s*#define\s+(\w+)\s+(0x[0-9A-Fa-f]+|\d+)[uUlL]*\s*")


def parse(path):
    values = {}
    for line in Path(path).read_text().splitlines():
        match = DEFINE.match(line)
        if match:
            values[match.group(1)] = int(match.group(2), 0)
    return values


def main():
    fw_path = sys.argv[1] if len(sys.argv) > 1 else DEFAULT_FW
    drv_path = sys.argv[2] if len(sys.argv) > 2 else DEFAULT_DRV

    fw = parse(fw_path)
    drv = parse(drv_path)
    if "BRIDGE_MAP_VERSION" in fw:
        fw["AT32_MAP_VERSION"] = fw["BRIDGE_MAP_VERSION"]

    errors = []
    checked = 0
    for name, value in sorted(drv.items()):
        if not name.startswith(("REG_", "MB_", "AT32_MAP_VERSION")):
            continue
        checked += 1
        if name not in fw:
            errors.append(f"missing in firmware: {name}")
        elif fw[name] != value:
            errors.append(
                f"{name}: firmware 0x{fw[name]:02x} != driver 0x{value:02x}"
            )

    if errors:
        print("\n".join(errors), file=sys.stderr)
        return 1
    print(f"protocol constants: {checked} match")
    return 0


if __name__ == "__main__":
    sys.exit(main())
