#!/usr/bin/env python3
"""Check the Python consumers against the canonical protocol vectors.

The JSON vectors are also compiled into the firmware and kernel C tests, so a
drift in the web daemon or the host reference helpers fails here.
"""
import importlib.util
import json
import pathlib
import unittest

import at32_ref

ROOT = pathlib.Path(__file__).resolve().parents[2]
VECTORS = json.loads(
    (ROOT / "protocol" / "at32f421_vectors.json").read_text(encoding="utf-8"))

SPEC = importlib.util.spec_from_file_location(
    "at32w1web", ROOT / "web" / "at32w1web.py")
web = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(web)


class CrcVectorTests(unittest.TestCase):
    def test_crc16_plain(self):
        for vector in VECTORS["crc16_plain"]:
            data = bytes.fromhex(vector["data"])
            self.assertEqual(at32_ref.crc16_ccitt_plain(data), vector["crc"])

    def test_crc8_ds18b20(self):
        for vector in VECTORS["crc8_ds18b20"]:
            data = bytes.fromhex(vector["data"])
            self.assertEqual(web.crc8_ds18b20(data), vector["crc"])


class TemperatureVectorTests(unittest.TestCase):
    def test_reference_helper(self):
        for vector in VECTORS["temperatures"]:
            self.assertEqual(at32_ref.temp_mc(vector["raw"]), vector["mc"])

    def test_web_map_decoder(self):
        for vector in VECTORS["temperatures"]:
            raw = vector["raw"]
            mapping = bytearray(256)
            mapping[0x10:0x12] = int(raw).to_bytes(2, "little", signed=True)
            self.assertEqual(web.map_temp_mc(mapping, 0), vector["mc"])


class ScratchpadVectorTests(unittest.TestCase):
    def test_scratchpads(self):
        for vector in VECTORS["scratchpads"]:
            sp = bytes.fromhex(vector["sp"])
            decoded = web.decode_scratchpad(sp)
            self.assertIsNotNone(decoded)
            # temp_c is a float; the raw register must survive the round trip.
            self.assertEqual(int(decoded["temp_c"] * 16), vector["temp_raw"])
            self.assertEqual(decoded["th"], vector["th"])
            self.assertEqual(decoded["tl"], vector["tl"])
            self.assertEqual(decoded["config"], vector["config"])
            self.assertEqual(decoded["resolution"], vector["resolution"])
            self.assertEqual(decoded["crc_ok"], vector["crc_ok"])


class Bank2VectorTests(unittest.TestCase):
    def test_frames(self):
        for vector in VECTORS["bank2"]:
            frame = bytes.fromhex(vector["frame"])
            if not vector["crc_ok"]:
                with self.assertRaises(ValueError):
                    at32_ref.parse_bank2(frame)
                continue
            _, valid, cycle = at32_ref.parse_bank2(frame)
            self.assertEqual(valid, vector["valid"])
            self.assertEqual(cycle, vector["cycle"])

    def test_corrupt_frame_is_rejected(self):
        frame = bytearray(bytes.fromhex(VECTORS["bank2"][0]["frame"]))
        frame[0] ^= 0x01
        with self.assertRaises(ValueError):
            at32_ref.parse_bank2(bytes(frame))


if __name__ == "__main__":
    unittest.main()
