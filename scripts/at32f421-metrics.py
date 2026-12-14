#!/usr/bin/env python3
"""Export AT32F421 DS18B20 metrics for node_exporter's textfile collector."""

import glob
import os
import re
import sys
import time

OUT = "/var/lib/prometheus/node-exporter/at32f421.prom"
BUS = int(os.environ.get("AT32_BUS", "3"))
ADDR = int(os.environ.get("AT32_ADDR", "0x42"), 0)
SYSFS = os.environ.get(
    "AT32_SCRATCHPADS",
    "/sys/bus/i2c/devices/%d-%04x/scratchpads" % (BUS, ADDR))
HWMON_GLOB = "/sys/class/hwmon/hwmon*"


def find_hwmon():
    for base in glob.glob(HWMON_GLOB):
        try:
            with open(os.path.join(base, "name")) as fh:
                if fh.read().strip() == "at32f421":
                    return base
        except OSError:
            continue
    return None


def read_temps(hwmon):
    temps = {}
    if not hwmon:
        return temps
    for path in glob.glob(os.path.join(hwmon, "temp*_input")):
        m = re.search(r"temp(\d+)_input$", path)
        if not m:
            continue
        label = os.path.join(hwmon, "temp%s_label" % m.group(1))
        try:
            with open(label) as fh:
                rom = fh.read().strip()
            with open(path) as fh:
                mc = int(fh.read().strip())
        except (OSError, ValueError):
            continue
        if rom.startswith("28-"):
            temps[rom] = mc / 1000.0
    return temps


def read_scratchpads():
    out = {}
    try:
        with open(SYSFS) as fh:
            lines = fh.read().splitlines()
    except OSError:
        return out
    for line in lines:
        m = re.match(
            r"(\d+) (\S+) th=(-?\d+) tl=(-?\d+) cfg=0x([0-9a-fA-F]+) "
            r"res=(\d+) crc=(\w+)", line)
        if not m:
            continue
        idx, rom, th, tl, cfg, res, crc = m.groups()
        out[rom] = {
            "index": int(idx),
            "th": int(th),
            "tl": int(tl),
            "config": int(cfg, 16),
            "res": int(res),
            "crc": 1 if crc == "ok" else 0,
        }
    return out


def metrics():
    hwmon = find_hwmon()
    temps = read_temps(hwmon)
    sps = read_scratchpads()
    rows = []
    for rom in sorted(sps):
        sp = sps[rom]
        idx = sp["index"]
        labels = 'rom="%s",index="%d"' % (rom, idx)
        if rom in temps:
            rows.append("ds18b20_temp_celsius{%s} %.3f" % (labels, temps[rom]))
        rows.append("ds18b20_th_celsius{%s} %d" % (labels, sp["th"]))
        rows.append("ds18b20_tl_celsius{%s} %d" % (labels, sp["tl"]))
        rows.append("ds18b20_config{%s} %d" % (labels, sp["config"]))
        rows.append("ds18b20_resolution_bits{%s} %d" % (labels, sp["res"]))
        rows.append("ds18b20_crc_ok{%s} %d" % (labels, sp["crc"]))
        rows.append("ds18b20_fault{%s} %d" %
                    (labels, 0 if (rom in temps and sp["crc"]) else 1))
    head = [
        "# HELP ds18b20_temp_celsius DS18B20 temperature in degrees Celsius",
        "# TYPE ds18b20_temp_celsius gauge",
    ]
    for name in ("th", "tl"):
        head += [
            "# HELP ds18b20_%s_celsius DS18B20 alarm threshold in degrees Celsius" % name,
            "# TYPE ds18b20_%s_celsius gauge" % name,
        ]
    head += [
        "# HELP ds18b20_config DS18B20 scratchpad config byte",
        "# TYPE ds18b20_config gauge",
        "# HELP ds18b20_resolution_bits DS18B20 resolution in bits",
        "# TYPE ds18b20_resolution_bits gauge",
        "# HELP ds18b20_crc_ok Scratchpad CRC is valid",
        "# TYPE ds18b20_crc_ok gauge",
        "# HELP ds18b20_fault Sensor read or CRC failure",
        "# TYPE ds18b20_fault gauge",
    ]
    return "\n".join(head + rows) + "\n"


def write_once():
    data = metrics()
    tmp = OUT + ".tmp"
    with open(tmp, "w") as fh:
        fh.write(data)
    os.chmod(tmp, 0o644)
    os.replace(tmp, OUT)


def main():
    os.makedirs(os.path.dirname(OUT), exist_ok=True)
    interval = float(sys.argv[1]) if len(sys.argv) > 1 else 2.0
    while True:
        try:
            write_once()
        except Exception as exc:  # keep the exporter alive
            print("at32f421-metrics: %s" % exc, file=sys.stderr)
        time.sleep(interval)


if __name__ == "__main__":
    main()
