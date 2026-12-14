#!/usr/bin/env python3
"""Hardware-free protocol tests for the bank-2 scratchpad cache.

The tests cover the stable parts of the ABI: register offsets, CRC-16, the
bank-2 frame layout, DS18B20 scratchpad decoding, temperature conversion and
the DS18B20-to-hwmon channel order.
"""
import importlib.util
import pathlib
import unittest

import at32_ref

ROOT = pathlib.Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("at32w1web", ROOT / "web" / "at32w1web.py")
web = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(web)


class ProtocolConstantsTests(unittest.TestCase):
    def test_bank2_layout(self):
        m = at32_ref.macro_value
        self.assertEqual(m("AT32_DEV_MAX"), 16)
        self.assertEqual(m("AT32_SCRATCH_STRIDE"), 9)
        self.assertEqual(m("AT32_SCRATCH_BANK_SIZE"), 144)
        self.assertEqual(m("AT32_SCRATCH_BANK_CRC_L"), 144)
        self.assertEqual(m("AT32_SCRATCH_BANK_CRC_H"), 145)
        self.assertEqual(m("AT32_SCRATCH_BANK_VALID_L"), 146)
        self.assertEqual(m("AT32_SCRATCH_BANK_VALID_H"), 147)
        self.assertEqual(m("AT32_SCRATCH_BANK_CYCLE_L"), 148)
        self.assertEqual(m("AT32_SCRATCH_BANK_CYCLE_H"), 149)
        self.assertEqual(m("AT32_SCRATCH_BANK_TOTAL"), 150)

    def test_bank_selectors(self):
        m = at32_ref.macro_value
        self.assertEqual(m("AT32_BANK_MAP"), 0)
        self.assertEqual(m("AT32_BANK_RAW"), 1)
        self.assertEqual(m("AT32_BANK_SCRATCH"), 2)
        self.assertEqual(m("AT32_BANK_INFO"), 3)
        self.assertEqual(m("REG_INFO_MAGIC_VALUE"), 0xB3)
        self.assertEqual(m("REG_INFO_SIZE"), 18)

    def test_map_offsets(self):
        m = at32_ref.macro_value
        self.assertEqual(m("REG_BANK"), 0x4B)
        self.assertEqual(m("REG_DS18B20"), 0x04)
        self.assertEqual(m("REG_TEMP"), 0x10)
        self.assertEqual(m("REG_TEMP_STATUS"), 0x30)
        self.assertEqual(m("REG_ROMS"), 0x80)
        self.assertEqual(m("AT32_FAMILY_DS18B20"), 0x28)


class Crc16Tests(unittest.TestCase):
    def test_standard_vector(self):
        self.assertEqual(at32_ref.crc16_ccitt_plain(b"123456789"), 0x29B1)

    def test_empty_and_zero(self):
        self.assertEqual(at32_ref.crc16_ccitt_plain(b""), 0xFFFF)
        self.assertEqual(at32_ref.crc16_ccitt_plain(b"\x00"), 0xE1F0)

    def test_frame_crc_round_trip(self):
        payload = bytes((i * 7) & 0xFF for i in range(144))
        crc = at32_ref.crc16_ccitt_plain(payload)
        frame = payload + crc.to_bytes(2, "little") + b"\x00\x00\x00\x00"
        self.assertEqual(at32_ref.parse_bank2(frame)[0], payload)


class TemperatureTests(unittest.TestCase):
    def test_positive_values(self):
        self.assertEqual(at32_ref.temp_mc(0x0191), 25062)
        self.assertEqual(at32_ref.temp_mc(16), 1000)
        self.assertEqual(at32_ref.temp_mc(0), 0)

    def test_negative_values_truncate_toward_zero(self):
        # The driver does raw * 1000 / 16 in C.  -1 -> -62.5 -> -62, not -63.
        self.assertEqual(at32_ref.temp_mc(-1), -62)
        self.assertEqual(at32_ref.temp_mc(-16), -1000)
        self.assertEqual(at32_ref.temp_mc(-0x8000 + 1), -2047937)

    def test_invalid_sentinel(self):
        self.assertIsNone(at32_ref.temp_mc(0x8000))


class ScratchpadTests(unittest.TestCase):
    def test_signed_th_tl_and_resolution(self):
        sp = at32_ref.encode_scratchpad(0x0191, -128, -1, 0x5F,
                                        web.crc8_ds18b20)
        d = web.decode_scratchpad(sp)
        self.assertEqual(d["th"], -128)
        self.assertEqual(d["tl"], -1)
        self.assertEqual(d["config"], 0x5F)
        self.assertEqual(d["resolution"], 11)
        self.assertTrue(d["crc_ok"])

    def test_all_resolutions(self):
        for config, res in ((0x1F, 9), (0x3F, 10), (0x5F, 11), (0x7F, 12)):
            sp = at32_ref.encode_scratchpad(25 * 16, 25, 20, config,
                                            web.crc8_ds18b20)
            self.assertEqual(web.decode_scratchpad(sp)["resolution"], res)

    def test_crc_mismatch(self):
        sp = bytearray(at32_ref.encode_scratchpad(0x0191, 75, 70, 0x7F,
                                                  web.crc8_ds18b20))
        sp[8] ^= 0x01
        self.assertFalse(web.decode_scratchpad(bytes(sp))["crc_ok"])

    def test_known_vector(self):
        sp = bytes([0xBE, 0x01, 75, 70, 0x7F, 0xFF, 0x02, 0x10, 0xFE])
        d = web.decode_scratchpad(sp)
        self.assertEqual((d["th"], d["tl"], d["config"], d["resolution"]),
                         (75, 70, 0x7F, 12))
        self.assertTrue(d["crc_ok"])


class Bank2FrameTests(unittest.TestCase):
    def setUp(self):
        self.scratchpads = [
            at32_ref.encode_scratchpad(25 * 16 + i, 30, 20, 0x7F,
                                       web.crc8_ds18b20)
            for i in range(16)
        ]

    def test_parse_valid_frame(self):
        frame = at32_ref.build_bank2(self.scratchpads, valid=0x8005, cycle=0x1234)
        self.assertEqual(len(frame), 150)
        payload, valid, cycle = at32_ref.parse_bank2(frame)
        self.assertEqual(payload, b"".join(self.scratchpads))
        self.assertEqual(valid, 0x8005)
        self.assertEqual(cycle, 0x1234)

    def test_each_scratchpad_stays_in_its_slot(self):
        frame = at32_ref.build_bank2(self.scratchpads, valid=0xFFFF)
        payload, _, _ = at32_ref.parse_bank2(frame)
        for idx in range(16):
            sp = payload[idx * 9:(idx + 1) * 9]
            d = web.decode_scratchpad(sp)
            self.assertTrue(d["crc_ok"])
            self.assertEqual(d["temp_c"], 25 + idx / 16)

    def test_crc_corruption_is_rejected(self):
        frame = bytearray(at32_ref.build_bank2(self.scratchpads))
        frame[0] ^= 0x01
        with self.assertRaisesRegex(ValueError, "CRC"):
            at32_ref.parse_bank2(bytes(frame))

    def test_truncated_frame_is_rejected(self):
        frame = at32_ref.build_bank2(self.scratchpads)
        with self.assertRaisesRegex(ValueError, "150"):
            at32_ref.parse_bank2(frame[:-1])

    def test_wrong_scratchpad_count_is_rejected(self):
        with self.assertRaises(ValueError):
            at32_ref.build_bank2(self.scratchpads[:15])


class ChannelOrderTests(unittest.TestCase):
    def _map(self, roms, count):
        m = bytearray(256)
        m[0x04] = count
        for slot, rom in enumerate(roms):
            m[0x80 + 8 * slot:0x80 + 8 * slot + 8] = rom
        return bytes(m)

    def test_non_ds18b20_slots_are_skipped(self):
        roms = [
            bytes([0x28, 1, 2, 3, 4, 5, 6, 7]),
            bytes([0x2D, 1, 2, 3, 4, 5, 6, 7]),
            bytes([0x28, 8, 9, 10, 11, 12, 13, 14]),
            bytes([0x3A, 1, 2, 3, 4, 5, 6, 7]),
            bytes([0x28, 15, 16, 17, 18, 19, 20, 21]),
        ]
        got = at32_ref.ds18b20_roms(self._map(roms, 3))
        self.assertEqual([r[1] for r in got], [1, 8, 15])

    def test_count_limits_channels(self):
        roms = [bytes([0x28, i] + [0] * 6) for i in range(1, 6)]
        got = at32_ref.ds18b20_roms(self._map(roms, 2))
        self.assertEqual([r[1] for r in got], [1, 2])

    def test_count_is_clamped_to_sixteen(self):
        roms = [bytes([0x28, i] + [0] * 6) for i in range(1, 17)]
        got = at32_ref.ds18b20_roms(self._map(roms, 99))
        self.assertEqual(len(got), 16)


if __name__ == "__main__":
    unittest.main()
