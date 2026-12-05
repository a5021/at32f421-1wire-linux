#!/usr/bin/env python3
"""Direct-I2C probe for the 400 kHz investigation (driver unbound).

Measures repeated read stability for different transfer lengths and map
regions, with the autonomous manager running and paused.  Run on the target
after stopping 1wirefs and unbinding the i2c client.
"""

import json
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import hil  # noqa: E402

REG_CMD = hil.reg("REG_CMD")
REG_MGR = hil.reg("REG_MGR")
REG_SPEED = hil.reg("REG_SPEED")


def wait_paused(i2c, want, timeout=10.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        mgr = i2c.read_reg(REG_MGR, 1)[0]
        if bool(mgr & 0x80) == want:
            return True
        time.sleep(0.1)
    return False


def stable_read(i2c, off, length):
    a = i2c.read_reg(off, length)
    b = i2c.read_reg(off, length)
    return a == b


def run_lengths(i2c, label, iterations):
    out = {}
    for length in (1, 2, 4, 8, 16, 32, 64, 128, 256):
        fails = 0
        t0 = time.monotonic()
        for _ in range(iterations):
            try:
                if length == 256:
                    m = i2c.read_map()
                    ok, _ = hil.map_valid(m)
                    if not ok:
                        fails += 1
                else:
                    if not stable_read(i2c, 0, length):
                        fails += 1
            except OSError:
                fails += 1
        ms = (time.monotonic() - t0) * 1000.0 / iterations
        out[length] = {"fail": fails, "n": iterations, "ms": round(ms, 2)}
        print("%s len=%3d fail=%3d/%3d avg=%.2fms" %
              (label, length, fails, iterations, ms))
    return out


def run_regions(i2c, label, iterations):
    regions = {
        "id": (0x00, 16),
        "temps": (0x10, 32),
        "status": (0x30, 16),
        "eeprom": (0x40, 16),
        "diag_a": (0x49, 16),
        "diag_b": (0x5C, 16),
        "cmd": (0x60, 16),
        "scratch": (0x70, 16),
        "roms": (0x80, 128),
    }
    out = {}
    for name, (off, length) in regions.items():
        fails = 0
        for _ in range(iterations):
            try:
                if not stable_read(i2c, off, length):
                    fails += 1
            except OSError:
                fails += 1
        out[name] = {"off": off, "len": length, "fail": fails, "n": iterations}
        print("%s region=%-7s off=%02x len=%3d fail=%3d/%3d" %
              (label, name, off, length, fails, iterations))
    return out


def main():
    i2c = hil.I2C()
    result = {"clock": None, "speed": None}
    try:
        prop = "/sys/bus/i2c/devices/i2c-%d/of_node/clock-frequency" % hil.I2C_BUS
        try:
            with open(prop, "rb") as fh:
                raw = fh.read()
            result["clock"] = int.from_bytes(raw, "big")
        except OSError:
            pass
        result["speed"] = i2c.read_reg(REG_SPEED, 1)[0]
        print("host clock bytes=%s value=%s bridge speed=%s" %
              (raw.hex() if result["clock"] else "-", result["clock"],
               result["speed"]))

        i2c.write_reg(REG_CMD, [5])
        time.sleep(1.0)
        result["running"] = run_lengths(i2c, "run", 200)
        result["running_regions"] = run_regions(i2c, "run", 100)

        i2c.write_reg(REG_CMD, [4])
        if not wait_paused(i2c, True):
            result["paused"] = "not reached"
        else:
            print("manager paused")
            result["paused"] = run_lengths(i2c, "paused", 200)
            result["paused_regions"] = run_regions(i2c, "paused", 100)
            i2c.write_reg(REG_CMD, [5])
            wait_paused(i2c, False)
    finally:
        i2c.close()
    print(json.dumps(result))


if __name__ == "__main__":
    main()
