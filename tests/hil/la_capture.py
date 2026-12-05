#!/usr/bin/env python3
"""Logic-analyzer helpers for the AT32F421 HIL tests.

The analyzer is a Saleae Logic (fx2lafw) driven by sigrok-cli on the Windows
host.  Wiring used on the bench:

    D0 -> 1-Wire (PA10)
    D1 -> I2C SDA
    D2 -> I2C SCL
    GND -> GND

Examples (run from the Linux host):

    ./la_capture.py capture i2c_read --ms 1200
    ./la_capture.py decode C:/tools/hil_i2c_read.sr
    ./la_capture.py stats C:/tools/hil_i2c_read.sr --rate 4m
"""

import argparse
import os
import shutil
import subprocess
import sys

SIGROK = os.environ.get(
    "SIGROK_CLI", "/mnt/c/tools/sigrok-cli/sigrok-cli.exe")
WIN_DIR = os.environ.get("SIGROK_WIN_DIR", "C:/tools")
OUT_DIR = os.path.abspath(os.path.join(os.path.dirname(__file__), "captures"))


def win_path(name):
    return WIN_DIR.rstrip("/") + "/" + name


def run(cmd, timeout=120):
    p = subprocess.run(cmd, text=True, capture_output=True, timeout=timeout)
    if p.returncode != 0:
        raise RuntimeError("%s\n%s" % (" ".join(cmd), p.stderr.strip()))
    return p.stdout


def capture(name, ms, rate="4m", channels="D0,D1,D2"):
    os.makedirs(OUT_DIR, exist_ok=True)
    remote = win_path("hil_%s.sr" % name)
    print("capturing %d ms at %s on %s -> %s" % (ms, rate, channels, remote))
    run([SIGROK, "-d", "fx2lafw", "--config", "samplerate=" + rate,
         "--time", str(ms), "--channels", channels, "-o", remote])
    local = os.path.join(OUT_DIR, "hil_%s.sr" % name)
    shutil.copyfile("/mnt/c/" + remote.replace("C:/", "").replace("\\", "/"),
                    local)
    print("saved", local, os.path.getsize(local), "bytes")
    return local


def decode(path, decoder):
    print("== %s ==" % decoder)
    print(run([SIGROK, "-i", path, "-P", decoder]))


def scl_stats(path, rate="4m"):
    """Measure SCL high/low/frequency from the D2 channel."""
    txt = run([SIGROK, "-i", path, "-C", "D2", "-O", "csv"])
    dt = 1.0 / float(rate.replace("m", "e6").replace("k", "e3"))
    vals = []
    for line in txt.splitlines():
        if not line or line[0] in ";logic":
            continue
        vals.append(line.strip() == "1")
    if not vals:
        raise SystemExit("no samples")
    highs, lows, periods = [], [], []
    run_len = 0
    state = vals[0]
    rise = None
    for i, v in enumerate(vals):
        if v == state:
            run_len += 1
            continue
        dur = run_len * dt
        (highs if state else lows).append(dur)
        if not state and v:          # low -> high edge
            if rise is not None:
                periods.append((i - rise) * dt)
            rise = i
        run_len = 1
        state = v
    highs = sorted(highs)
    lows = sorted(lows)
    periods = sorted(periods)

    def med(v):
        return v[len(v) // 2] if v else 0.0

    def pct(v, p):
        return v[min(len(v) - 1, int(len(v) * p))] if v else 0.0

    freq = (1.0 / med(periods)) if periods else 0.0
    print("SCL: edges=%d high_med=%.3fus low_med=%.3fus "
          "period_med=%.3fus freq=%.1fkHz" %
          (len(periods), med(highs) * 1e6, med(lows) * 1e6,
           med(periods) * 1e6, freq / 1000.0))
    if periods:
        print("     period min=%.3fus p95=%.3fus max=%.3fus" %
              (periods[0] * 1e6, pct(periods, 0.95) * 1e6,
               periods[-1] * 1e6))


def ow_stats(path, rate="4m"):
    txt = run([SIGROK, "-i", path, "-C", "D0", "-O", "csv"])
    dt = 1.0 / float(rate.replace("m", "e6").replace("k", "e3"))
    vals = []
    for line in txt.splitlines():
        if not line or line[0] in ";logic":
            continue
        vals.append(line.strip() == "1")
    if not vals:
        raise SystemExit("no samples")
    runs = []
    state = vals[0]
    n = 0
    for v in vals:
        if v == state:
            n += 1
        else:
            runs.append((state, n * dt))
            state = v
            n = 1
    runs.append((state, n * dt))
    highs = [d for s, d in runs if s]
    reset, presence, short, long0 = [], [], [], []
    expect_presence = False
    for state, dur in runs:
        if state:
            continue
        if dur >= 300e-6:
            reset.append(dur)
            expect_presence = True
        elif expect_presence:
            presence.append(dur)
            expect_presence = False
        elif dur < 20e-6:
            short.append(dur)
        elif dur < 300e-6:
            long0.append(dur)

    def show(name, v):
        if not v:
            print("%-10s n=0" % name)
            return
        v = sorted(v)
        print("%-10s n=%d min=%.1fus med=%.1fus max=%.1fus" %
              (name, len(v), v[0] * 1e6, v[len(v) // 2] * 1e6, v[-1] * 1e6))

    print("1-Wire (D0) low pulses:")
    show("reset", reset)
    show("presence", presence)
    show("slot<20us", short)
    show("slot20-300", long0)
    show("high", highs)


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    c = sub.add_parser("capture")
    c.add_argument("name")
    c.add_argument("--ms", type=int, default=1200)
    c.add_argument("--rate", default="4m")
    c.add_argument("--channels", default="D0,D1,D2")
    d = sub.add_parser("decode")
    d.add_argument("file")
    st = sub.add_parser("stats")
    st.add_argument("file")
    st.add_argument("--rate", default="4m")
    ow = sub.add_parser("ow-stats")
    ow.add_argument("file")
    ow.add_argument("--rate", default="4m")
    args = ap.parse_args()
    if args.cmd == "capture":
        capture(args.name, args.ms, args.rate, args.channels)
    elif args.cmd == "decode":
        decode(args.file, "i2c:scl=D2:sda=D1")
        decode(args.file, "onewire_link:owr=D0")
    elif args.cmd == "stats":
        scl_stats(args.file, args.rate)
    elif args.cmd == "ow-stats":
        ow_stats(args.file, args.rate)


if __name__ == "__main__":
    sys.exit(main())
