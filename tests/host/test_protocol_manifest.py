#!/usr/bin/env python3
"""Contract tests against the canonical firmware protocol manifest.

The firmware generates protocol/at32f421_manifest.json; this repository vendors
it byte for byte.  Each test pins one mirror: the Linux C header, the map
CRC-skip sets, the ioctl ABI, and the web daemon's local constants.
"""
import importlib.util
import pathlib
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location(
    "check_manifest", ROOT / "scripts" / "check-manifest.py")
check_manifest = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(check_manifest)

MANIFEST = check_manifest.load_manifest()
CONSTANTS = MANIFEST["constants"]


class ManifestShapeTests(unittest.TestCase):
    def test_schema_and_protocol_version(self):
        self.assertEqual(MANIFEST["schema"], 1)
        self.assertEqual(MANIFEST["protocol_version"],
                         CONSTANTS["BRIDGE_MAP_VERSION"])

    def test_every_alias_target_exists(self):
        missing = sorted({target for target in check_manifest.ALIASES.values()
                          if target not in CONSTANTS})
        self.assertEqual(missing, [])

    def test_structural_constants(self):
        self.assertEqual(CONSTANTS["REG_MAP_SIZE"], 256)
        self.assertEqual(CONSTANTS["DEV_MAX"], 16)
        self.assertEqual(CONSTANTS["REG_SCRATCH_STRIDE"], 9)
        self.assertEqual(CONSTANTS["REG_SCRATCH_BANK_SIZE"], 144)
        self.assertEqual(CONSTANTS["REG_SCRATCH_BANK_TOTAL"], 150)
        self.assertEqual(CONSTANTS["I2C_ADDR7"], 0x42)

    def test_family_codes(self):
        self.assertEqual(CONSTANTS["OW_FAMILY_DS18B20"], 0x28)
        self.assertEqual(CONSTANTS["OW_FAMILY_DS2431"], 0x2D)
        self.assertEqual(CONSTANTS["OW_FAMILY_DS2413"], 0x3A)

    def test_ow_status_values(self):
        for index, name in enumerate(("OW_OK", "OW_BUSY", "OW_NO_PRESENCE",
                                      "OW_CRC_ERROR", "OW_PARAM",
                                      "OW_BUS_ERROR", "OW_END",
                                      "OW_TIMEOUT")):
            self.assertEqual(CONSTANTS[name], index)

    def test_version_policy_is_shared(self):
        header = (ROOT / "protocol" / "at32f421_regs.h").read_text()
        self.assertIn("at32_map_version_compatible", header)
        self.assertIn("version >= AT32_MAP_VERSION_MIN", header)
        self.assertEqual(
            check_manifest.at32_ref.macro_value("AT32_MAP_VERSION"),
            CONSTANTS["BRIDGE_MAP_VERSION"])

    def test_upstream_sha_is_recorded(self):
        sha = (ROOT / "protocol" / "UPSTREAM_SHA").read_text().strip()
        self.assertRegex(sha, r"^[0-9a-f]{40}$")


class HeaderMirrorTests(unittest.TestCase):
    def test_linux_header_matches_manifest(self):
        self.assertEqual(check_manifest.check_header(MANIFEST), [])

    def test_map_crc_skip_sets_match_manifest(self):
        self.assertEqual(check_manifest.check_crc_skip(MANIFEST), [])

    def test_magic_value_is_named(self):
        self.assertEqual(check_manifest.check_magic_value(MANIFEST), [])


class IoctlMirrorTests(unittest.TestCase):
    def test_ctypes_mirrors_match_ioctl_header(self):
        self.assertEqual(check_manifest.check_ioctl(MANIFEST), [])

    def test_raw_request_size(self):
        structs, _ = check_manifest.parse_ioctl_header()
        # 3 bytes, pad, u16, tx[25], rx[32], flags, status, tail padding.
        self.assertEqual(structs["at32_raw_req"]["size"], 66)
        self.assertEqual(structs["at32_ds2431_req"]["size"], 9)
        self.assertEqual(structs["at32_ds2431_window"]["size"], 34)

    def test_web_constants_match_manifest(self):
        self.assertEqual(check_manifest.check_web_constants(MANIFEST), [])


if __name__ == "__main__":
    unittest.main()
