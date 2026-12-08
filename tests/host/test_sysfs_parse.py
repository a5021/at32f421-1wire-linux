#!/usr/bin/env python3
"""Hardware-free tests for sysfs/hwmon text parsing.

Two consumers are covered against synthetic trees that mirror what the
driver and hwmon actually expose on the bench:

- ``scripts/at32f421-metrics.py``: hwmon discovery, ``tempN_input``/``label``
  units and the ``scratchpads`` line format, plus the Prometheus payload.
- ``web/at32w1web.py``: register-map temperature decoding, ``pio`` text
  forms and the ``status`` aggregator.

Nothing here touches real sysfs; every path is redirected to a temporary
directory.
"""
import importlib.util
import pathlib
import re
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]


def load(name, rel):
    spec = importlib.util.spec_from_file_location(name, ROOT / rel)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


metrics = load("at32metrics", "scripts/at32f421-metrics.py")
web = load("at32w1web_parse", "web/at32w1web.py")

PROM_LINE = re.compile(r"^[a-z0-9_]+\{[^}]*\} -?[0-9.]+$")


def build_map(ds18b20, temps, roms, devices=None):
    """Build a 256-byte register map with DS18B20 slots and temperatures."""
    m = bytearray(256)
    m[0x03] = len(roms) if devices is None else devices
    m[0x04] = ds18b20
    for i, raw in enumerate(temps):
        m[0x10 + 2 * i:0x12 + 2 * i] = (int(raw) & 0xFFFF).to_bytes(
            2, "little")
    for slot, rom in enumerate(roms):
        m[0x80 + 8 * slot:0x88 + 8 * slot] = bytes(rom)
    return bytes(m)


def rom(tag, family=0x28):
    return bytes([family, 0, 0, 0, 0, 0, 0, tag])


def rid(tag):
    return "28-%012x%02x" % (0, tag)


class TempFileMixin(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = pathlib.Path(self._tmp.name)

    def tearDown(self):
        self._tmp.cleanup()

    def patch(self, obj, name, value):
        old = getattr(obj, name)
        setattr(obj, name, value)
        self.addCleanup(setattr, obj, name, old)


class ScratchpadParseTests(TempFileMixin):
    SAMPLE = """\
0 28-20789207000067 th=25 tl=15 cfg=0x7f res=12 crc=ok
1 28-78b8ac0b00002c th=-128 tl=-1 cfg=0x1f res=9 crc=bad
2 28-6469ab0b00001f th=17 tl=7 cfg=0x5F res=11 crc=ok
not a scratchpad line
3 28-fcaeaa0b0000f3 th=127 tl=-128 cfg=0x00 res=9 crc=ok   
"""

    def write(self, text):
        path = self.tmp / "scratchpads"
        path.write_text(text)
        self.patch(metrics, "SYSFS", str(path))
        return metrics.read_scratchpads()

    def test_parses_every_field(self):
        sp = self.write(self.SAMPLE)
        self.assertEqual(len(sp), 4)
        first = sp["28-20789207000067"]
        self.assertEqual(first["index"], 0)
        self.assertEqual((first["th"], first["tl"]), (25, 15))
        self.assertEqual(first["config"], 0x7F)
        self.assertEqual(first["res"], 12)
        self.assertEqual(first["crc"], 1)

    def test_signed_thresholds(self):
        sp = self.write(self.SAMPLE)
        self.assertEqual(sp["28-78b8ac0b00002c"]["th"], -128)
        self.assertEqual(sp["28-78b8ac0b00002c"]["tl"], -1)
        self.assertEqual(sp["28-fcaeaa0b0000f3"]["th"], 127)
        self.assertEqual(sp["28-fcaeaa0b0000f3"]["tl"], -128)

    def test_crc_verdict_and_hex_case(self):
        sp = self.write(self.SAMPLE)
        self.assertEqual(sp["28-78b8ac0b00002c"]["crc"], 0)
        self.assertEqual(sp["28-6469ab0b00001f"]["config"], 0x5F)

    def test_malformed_lines_are_skipped(self):
        sp = self.write(self.SAMPLE)
        self.assertNotIn("not", sp)
        sp = self.write("")
        self.assertEqual(sp, {})
        self.patch(metrics, "SYSFS", str(self.tmp / "missing"))
        self.assertEqual(metrics.read_scratchpads(), {})


class HwmonTests(TempFileMixin):
    def make_hwmon(self, name, files):
        base = self.tmp / ("hwmon_%s" % name)
        base.mkdir()
        (base / "name").write_text(name + "\n")
        for fname, value in files.items():
            (base / fname).write_text(value)
        self.patch(metrics, "HWMON_GLOB", str(self.tmp / "hwmon_*"))
        return base

    def test_find_hwmon_matches_the_name(self):
        other = self.tmp / "hwmon_other"
        other.mkdir()
        (other / "name").write_text("rk808\n")
        want = self.make_hwmon("at32f421", {})
        self.assertEqual(metrics.find_hwmon(), str(want))

    def test_find_hwmon_returns_none_without_a_match(self):
        base = self.tmp / "hwmon_other"
        base.mkdir()
        (base / "name").write_text("other\n")
        self.patch(metrics, "HWMON_GLOB", str(self.tmp / "hwmon_*"))
        self.assertIsNone(metrics.find_hwmon())

    def test_find_hwmon_skips_unreadable_dirs(self):
        broken = self.tmp / "hwmon_aaa"
        broken.mkdir()
        want = self.make_hwmon("at32f421", {})
        self.assertEqual(metrics.find_hwmon(), str(want))

    def test_temps_use_labels_and_milli_degrees(self):
        hw = self.make_hwmon("at32f421", {
            "temp1_input": "24750\n",
            "temp1_label": "28-20789207000067\n",
            "temp2_input": "25000\n",
            "temp2_label": "28-78b8ac0b00002c\n",
        })
        self.assertEqual(metrics.read_temps(str(hw)), {
            "28-20789207000067": 24.75,
            "28-78b8ac0b00002c": 25.0,
        })

    def test_temps_skip_invalid_and_foreign_channels(self):
        hw = self.make_hwmon("at32f421", {
            "temp1_input": "N/A\n",
            "temp1_label": "28-20789207000067\n",
            "temp2_input": "24000\n",
            "temp2_label": "chip\n",
            "temp3_input": "24100\n",
        })
        self.assertEqual(metrics.read_temps(str(hw)), {})

    def test_temps_without_hwmon(self):
        self.assertEqual(metrics.read_temps(None), {})


class MetricsTests(TempFileMixin):
    def prepare(self, scratchpads, hwmon):
        sp = self.tmp / "scratchpads"
        sp.write_text(scratchpads)
        self.patch(metrics, "SYSFS", str(sp))
        base = self.tmp / "hwmon_at32"
        base.mkdir()
        (base / "name").write_text("at32f421\n")
        for fname, value in hwmon.items():
            (base / fname).write_text(value)
        self.patch(metrics, "HWMON_GLOB", str(self.tmp / "hwmon_*"))
        return metrics.metrics()

    def test_payload_shape(self):
        text = self.prepare(
            "0 28-20789207000067 th=25 tl=15 cfg=0x7f res=12 crc=ok\n"
            "1 28-78b8ac0b00002c th=75 tl=70 cfg=0x7f res=12 crc=ok\n",
            {"temp1_input": "24750\n",
             "temp1_label": "28-20789207000067\n",
             "temp2_input": "24500\n",
             "temp2_label": "28-78b8ac0b00002c\n"})
        self.assertTrue(text.endswith("\n"))
        body = [ln for ln in text.splitlines() if not ln.startswith("#")]
        self.assertTrue(body)
        for line in body:
            self.assertRegex(line, PROM_LINE)
        for name in ("temp_celsius", "th_celsius", "tl_celsius", "config",
                     "resolution_bits", "crc_ok", "fault"):
            self.assertIn("# TYPE ds18b20_%s" % name, text)

    def test_fault_reflects_missing_temp_or_bad_crc(self):
        text = self.prepare(
            "0 28-20789207000067 th=25 tl=15 cfg=0x7f res=12 crc=ok\n"
            "1 28-78b8ac0b00002c th=75 tl=70 cfg=0x7f res=12 crc=bad\n",
            {"temp1_input": "24750\n",
             "temp1_label": "28-20789207000067\n"})
        self.assertIn(
            'ds18b20_fault{rom="28-20789207000067",index="0"} 0', text)
        self.assertIn(
            'ds18b20_fault{rom="28-78b8ac0b00002c",index="1"} 1', text)
        # No hwmon channel for the second sensor: no temperature sample.
        temps = [ln for ln in text.splitlines()
                 if ln.startswith("ds18b20_temp_celsius")]
        self.assertEqual(len(temps), 1)

    def test_rows_are_sorted_by_rom(self):
        text = self.prepare(
            "0 28-ff000000000001 th=1 tl=0 cfg=0x7f res=12 crc=ok\n"
            "1 28-00000000000002 th=2 tl=0 cfg=0x7f res=12 crc=ok\n", {})
        roms = re.findall(r'rom="([^"]+)"', text)
        unique = list(dict.fromkeys(roms))
        self.assertEqual(unique, sorted(unique))

    def test_empty_scratchpads_yield_headers_only(self):
        text = self.prepare("", {})
        body = [ln for ln in text.splitlines() if not ln.startswith("#")]
        self.assertEqual(body, [])

    def test_write_once_replaces_atomically(self):
        out = self.tmp / "out" / "at32f421.prom"
        out.parent.mkdir()
        self.patch(metrics, "OUT", str(out))
        self.patch(metrics, "SYSFS", str(self.tmp / "nope"))
        self.patch(metrics, "HWMON_GLOB", str(self.tmp / "none*"))
        metrics.write_once()
        self.assertTrue(out.read_text().startswith("# HELP"))
        self.assertEqual(out.stat().st_mode & 0o777, 0o644)
        self.assertEqual(list(out.parent.glob("*.tmp")), [])


class MapDecodeTests(TempFileMixin):
    def use_map(self, data):
        (self.tmp / "raw").write_bytes(data)
        self.patch(web, "BRIDGE", str(self.tmp))

    def test_positive_and_scaled_temperature(self):
        m = build_map(1, [0x0191], [rom(7)])
        self.use_map(m)
        self.assertEqual(web.read_temps()[0]["mc"], 25062)

    def test_negative_temperatures_are_signed(self):
        m = build_map(1, [-1], [rom(7)])
        self.use_map(m)
        self.assertEqual(web.map_temp_mc(m, 0), -62)
        self.assertEqual(web.read_temps()[0]["mc"], -62)
        self.assertEqual(web.ds18b20_base()[0]["temp_mc"], -62)

    def test_negative_integer_degree(self):
        m = build_map(1, [-16], [rom(7)])
        self.assertEqual(web.map_temp_mc(m, 0), -1000)

    def test_no_conversion_sentinel(self):
        m = build_map(1, [0x8000], [rom(7)])
        self.use_map(m)
        self.assertIsNone(web.read_temps()[0]["mc"])
        self.assertIsNone(web.ds18b20_base()[0]["temp_mc"])

    def test_count_is_clamped_to_sixteen(self):
        temps = [100 + i for i in range(20)]
        roms = [rom(i + 1) for i in range(16)]
        m = build_map(20, temps, roms)
        self.use_map(m)
        self.assertEqual(len(web.read_temps()), 16)
        self.assertEqual(len(web.ds18b20_base()), 16)

    def test_non_ds18b20_slots_are_skipped(self):
        roms = [rom(1), rom(2, family=0x2D), rom(3), rom(4, family=0x3A),
                rom(5)]
        m = build_map(3, [160, 320, 480], roms)
        self.use_map(m)
        self.assertEqual([t["id"] for t in web.read_temps()],
                         [rid(1), rid(3), rid(5)])

    def test_short_or_missing_map(self):
        self.use_map(b"\x00" * 255)
        self.assertEqual(web.read_temps(), [])
        self.assertEqual(web.ds18b20_base(), [])
        self.patch(web, "BRIDGE", str(self.tmp / "absent"))
        self.assertEqual(web.read_temps(), [])

    def test_channel_without_rom_falls_back_to_a_name(self):
        m = build_map(2, [160, 320], [rom(1)])
        self.use_map(m)
        self.assertEqual([t["id"] for t in web.read_temps()],
                         [rid(1), "temp2"])


class PioAndStatusTests(TempFileMixin):
    def setUp(self):
        super().setUp()
        self.bridge = self.tmp / "bridge"
        self.bridge.mkdir()
        self.fuse = self.tmp / "fuse"
        (self.fuse / "bridge").mkdir(parents=True)
        self.patch(web, "BRIDGE", str(self.bridge))
        self.patch(web, "FUSE", str(self.fuse))

    def write(self, name, text):
        (self.bridge / name).write_text(text)

    def test_pio_text_forms(self):
        for text, want in (("0x5a\n", 90), ("90\n", 90), ("0X5A\n", 90)):
            self.write("pio", text)
            self.assertEqual(web.read_pio(), (want, text.strip()))
        self.write("pio", "invalid\n")
        self.assertEqual(web.read_pio(), (None, "invalid"))
        self.write("pio", "garbage\n")
        self.assertEqual(web.read_pio(), (None, "garbage"))
        (self.bridge / "pio").unlink()
        self.assertEqual(web.read_pio(), (None, None))

    def test_status_parses_text_files(self):
        self.write("version", "8\n")
        self.write("devices", "devices=9 ds18b20=7\n")
        self.write("health", "health=0x91 err_bus=3\n")
        self.write("speed", "100\n")
        self.write("rtc", "1796704545\n")
        self.write("pio", "0x5a\n")
        (self.fuse / "bridge" / "paused").write_text("1\n")
        m = build_map(1, [160], [rom(1)])
        (self.bridge / "raw").write_bytes(m)
        st = web.status()
        self.assertEqual(st["version"], "8")
        self.assertEqual(st["devices"], "devices=9 ds18b20=7")
        self.assertEqual(st["health_byte"], 0x91)
        self.assertEqual(st["err_bus"], 3)
        self.assertEqual(st["health_bits"], ["BUSERR", "RECOVERED", "SW_RESET"])
        self.assertEqual(st["speed"], "100")
        self.assertEqual(st["rtc"], 1796704545)
        self.assertEqual(st["paused"], "1")
        self.assertEqual((st["pio_raw"], st["latches"], st["pins"]), (90, 3, 0))
        self.assertEqual(st["temps"], [{"id": rid(1), "mc": 10000}])
        self.assertTrue(st["map_present"])

    def test_status_paused_falls_back_to_the_map(self):
        m = bytearray(build_map(0, [], []))
        m[0x65] = 0x80
        (self.bridge / "raw").write_bytes(bytes(m))
        self.assertEqual(web.status()["paused"], "1")

    def test_status_without_optional_files(self):
        st = web.status()
        self.assertIsNone(st["health_byte"])
        self.assertIsNone(st["err_bus"])
        self.assertEqual(st["health_bits"], [])
        self.assertIsNone(st["rtc"])
        self.assertIsNone(st["rtc_delta"])
        self.assertEqual(st["temps"], [])
        self.assertFalse(st["map_present"])

    def test_status_tolerates_bad_rtc(self):
        self.write("rtc", "not-a-time\n")
        st = web.status()
        self.assertIsNone(st["rtc"])
        self.assertIsNone(st["rtc_delta"])


if __name__ == "__main__":
    unittest.main()
