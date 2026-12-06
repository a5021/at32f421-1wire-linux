#!/usr/bin/env python3
"""Dense mixed-load test for the deployed 1-Wire stack.

Reads the bridge map, temperatures, DS2413 state and cached DS2431 EEPROM from
several threads for a configurable number of minutes.  Reports per-workload
error counts and latency percentiles, checks dmesg, failed units and the
bridge health registers.

Run on the target with the driver and 1wirefs active:

    python3 tests/hil/dense.py --minutes 10 --threads 12 --json /tmp/dense.json
"""

import argparse
import hashlib
import json
import os
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import hil  # noqa: E402

FUSE = hil.FUSE_ROOT
SYSFS = hil.SYSFS
RAW = os.path.join(SYSFS, "raw")
STATE = None
EEPROM = None
TEMPS = []
# Recorded from the first read in main(); a soak only needs the contents to
# stay stable, not to match a value from another bench session.
EEPROM_MD5 = None

for root, _dirs, files in os.walk(os.path.join(FUSE, "devices")):
    if "temperature" in files:
        TEMPS.append(os.path.join(root, "temperature"))
    if "state" in files:
        STATE = os.path.join(root, "state")
    if "eeprom" in files:
        EEPROM = os.path.join(root, "eeprom")


class Stats:
    def __init__(self):
        self.lock = threading.Lock()
        self.ok = 0
        self.errors = 0
        self.first = []
        self.lat = {"map": [], "temp": [], "state": [], "eeprom": []}

    def add(self, kind, ok, ms, detail=""):
        with self.lock:
            if ok:
                self.ok += 1
                if len(self.lat[kind]) < 500000:
                    self.lat[kind].append(ms)
            else:
                self.errors += 1
                if len(self.first) < 10:
                    self.first.append("%s: %s" % (kind, detail))


STATS = Stats()
STOP = threading.Event()


def read_file(path):
    with open(path, "rb") as fh:
        return fh.read()


def do_map():
    data = read_file(RAW)
    ok, why = hil.map_valid(data)
    return ok, why


def do_temp():
    for path in TEMPS:
        v = int(read_file(path).strip())
        if not (-55000 < v < 125000):
            return False, "%s=%d" % (path, v)
    return True, ""


def do_state():
    v = read_file(STATE).strip()
    if not v.startswith(b"0x"):
        return False, v.decode(errors="replace")
    return True, ""


def do_eeprom():
    data = read_file(EEPROM)
    if len(data) != 128:
        return False, "len=%d" % len(data)
    md5 = hashlib.md5(data).hexdigest()
    if EEPROM_MD5 is not None and md5 != EEPROM_MD5:
        return False, "md5=%s" % md5
    return True, ""


JOBS = [("map", do_map)] * 6 + [("temp", do_temp)] * 3 + [
    ("state", do_state)] * 2 + [("eeprom", do_eeprom)]


def worker(kind, fn):
    while not STOP.is_set():
        t0 = time.monotonic()
        try:
            ok, why = fn()
        except OSError as exc:
            ok, why = False, str(exc)
        except Exception as exc:  # noqa: BLE001 - report anything
            ok, why = False, "%s: %s" % (type(exc).__name__, exc)
        ms = (time.monotonic() - t0) * 1000.0
        STATS.add(kind, ok, ms, why)


def percentiles(values):
    if not values:
        return {}
    v = sorted(values)
    def pct(p):
        return round(v[min(len(v) - 1, int(len(v) * p))], 2)
    return {"n": len(v), "p50": pct(0.50), "p95": pct(0.95),
            "p99": pct(0.99), "max": round(v[-1], 2)}


def health():
    try:
        text = read_file(os.path.join(FUSE, "bridge", "health")).decode()
        return text.strip()
    except OSError:
        return "unavailable"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--minutes", type=float, default=10.0)
    ap.add_argument("--threads", type=int, default=len(JOBS))
    ap.add_argument("--json", default="")
    args = ap.parse_args()

    if not TEMPS or not STATE or not EEPROM:
        raise SystemExit("missing FUSE device files")
    if not os.path.exists(RAW):
        raise SystemExit("missing sysfs raw attribute")

    print("dense: %d minutes, %d threads, %d temps" %
          (args.minutes, args.threads, len(TEMPS)))
    clear = os.path.join(SYSFS, "clear")
    if os.path.exists(clear):
        try:
            with open(clear, "w") as fh:
                fh.write("1")
            time.sleep(1.0)
        except OSError:
            pass
    print("health before:", health())
    global EEPROM_MD5
    try:
        EEPROM_MD5 = hashlib.md5(read_file(EEPROM)).hexdigest()
    except OSError as exc:
        raise SystemExit("cannot read EEPROM: %s" % exc)
    print("eeprom baseline:", EEPROM_MD5)
    rss0 = hil.fuse_rss()
    dmesg0 = hil.dmesg_errors()
    start = time.monotonic()
    deadline = start + args.minutes * 60.0

    threads = []
    for i in range(args.threads):
        kind, fn = JOBS[i % len(JOBS)]
        t = threading.Thread(target=worker, args=(kind, fn), daemon=True)
        t.start()
        threads.append(t)

    next_report = start + 30.0
    while time.monotonic() < deadline:
        time.sleep(5)
        now = time.monotonic()
        if now >= next_report:
            elapsed = now - start
            with STATS.lock:
                ops, err = STATS.ok + STATS.errors, STATS.errors
            print("%5.0fs ops=%d errors=%d health=%s" %
                  (elapsed, ops, err, health()))
            next_report += 30.0

    STOP.set()
    for t in threads:
        t.join(timeout=10)
    elapsed = time.monotonic() - start

    # Final clean-read verification.
    fail = 0
    for _ in range(100):
        try:
            ok, _ = do_map()
            if not ok:
                fail += 1
        except OSError:
            fail += 1
    dmesg1 = hil.dmesg_errors()
    rss1 = hil.fuse_rss()

    lat = {k: percentiles(v) for k, v in STATS.lat.items()}
    report = {
        "minutes": args.minutes,
        "threads": args.threads,
        "elapsed_s": round(elapsed, 1),
        "ops": STATS.ok + STATS.errors,
        "errors": STATS.errors,
        "first_errors": STATS.first,
        "latency_ms": lat,
        "health_before": health(),
        "health_after": health(),
        "final_100_map_fail": fail,
        "dmesg_new": len(dmesg1) - len(dmesg0),
        "fuse_rss_kb": [rss0, rss1],
        "failed_units": hil.failed_units(),
    }
    print(json.dumps(report, indent=2))
    if args.json:
        with open(args.json, "w") as fh:
            json.dump(report, fh, indent=2)
    ok = (STATS.errors == 0 and fail == 0 and
          len(dmesg1) <= len(dmesg0) and report["failed_units"] == 0)
    if rss0 and rss1:
        ok = ok and rss1 <= rss0 * 1.20 + 4096
    print("RESULT:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
