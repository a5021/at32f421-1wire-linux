#!/usr/bin/env python3
"""Static contracts for the kernel driver that host tests can check cheaply.

These tests do not build the module.  They pin the parts of the source that
must stay in sync with the bank-2 protocol and the hwmon ABI, so a refactor
cannot silently drop an attribute or reinterpret the scratchpad frame.
"""
import pathlib
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
DRIVER = (ROOT / "kernel" / "at32f421_w1.c").read_text()
DECODE = (ROOT / "protocol" / "at32f421_decode.h").read_text()
REGS = (ROOT / "protocol" / "at32f421_regs.h").read_text()
FUSE = (ROOT / "fuse" / "src" / "1wirefs.c").read_text()


class VersionPolicyTests(unittest.TestCase):
    def test_header_exposes_the_compatibility_helper(self):
        self.assertIn("at32_map_version_compatible", REGS)
        self.assertIn("version >= AT32_MAP_VERSION", REGS)

    def test_driver_uses_the_shared_helper(self):
        self.assertIn("at32_map_version_compatible", DRIVER)
        self.assertNotIn("REG_VERSION] >= AT32_MAP_VERSION", DRIVER)

    def test_fuse_uses_the_shared_helper(self):
        self.assertIn("at32_map_version_compatible", FUSE)
        self.assertNotIn("REG_VERSION] < AT32_MAP_VERSION", FUSE)


class SysfsContractTests(unittest.TestCase):
    def test_expected_attributes_exist(self):
        for attr in ("version", "devices", "temps", "scratchpads", "health",
                     "speed", "rtc", "selected", "pio",
                     "rescan", "reset", "clear", "fault"):
            self.assertRegex(DRIVER, r"DEVICE_ATTR_\w+\(%s\)" % attr)

    def test_binary_attributes_exist(self):
        for attr in ("raw", "mailbox"):
            self.assertRegex(DRIVER, r'attr\.name = "%s"' % attr)

    def test_scratchpads_requires_bank2(self):
        self.assertIn("AT32_BANK_SCRATCH", DRIVER)
        self.assertIn("AT32_SCRATCH_BANK_TOTAL", DRIVER)
        self.assertIn("at32_scratch_bank_crc_ok(buf)", DRIVER)
        self.assertIn("at32_scratch_bank_valid(buf)", DRIVER)
        self.assertIn("AT32F421_DECODE_H", DECODE)

    def test_scratchpad_valid_bitmap_is_per_sensor(self):
        self.assertIn("d->scratch_valid & (1u << ds)", DRIVER)

    def test_scratchpads_report_resolution_and_signed_limits(self):
        self.assertIn("at32_scratch_decode(sp, &info)", DRIVER)
        self.assertIn("info.th", DRIVER)
        self.assertIn("info.tl", DRIVER)
        self.assertIn("info.config", DRIVER)
        self.assertIn("info.resolution", DRIVER)
        self.assertIn('info.crc_ok ? "ok" : "bad"', DRIVER)


class HwmonContractTests(unittest.TestCase):
    def test_all_sixteen_channels_are_registered(self):
        info = DRIVER.split("HWMON_CHANNEL_INFO(temp,", 1)[1].split("),", 1)[0]
        self.assertEqual(info.count("AT32_TEMP_CFG"), 16)

    def test_hwmon_attributes(self):
        for attr in ("hwmon_temp_input", "hwmon_temp_label", "hwmon_temp_max",
                     "hwmon_temp_min", "hwmon_temp_fault"):
            self.assertIn(attr, DRIVER)

    def test_hwmon_is_created_and_removed(self):
        self.assertIn("hwmon_device_register_with_info", DRIVER)
        self.assertIn("hwmon_device_unregister", DRIVER)
        self.assertIn("at32_hwmon_chip", DRIVER)

    def test_label_uses_the_rom(self):
        self.assertIn("at32_map_ds18b20_rom(d->map, channel)", DRIVER)
        self.assertIn('"%02x-%02x%02x%02x%02x%02x%02x%02x"', DRIVER)


class DecodeContractTests(unittest.TestCase):
    def test_driver_uses_the_shared_header(self):
        self.assertIn('#include "at32f421_decode.h"', DRIVER)

    def test_pure_helpers_live_in_the_header(self):
        for name in ("at32_crc16_plain", "at32_crc8_ds18b20",
                     "at32_temp_mc", "at32_scratch_decode",
                     "at32_map_ds18b20_rom", "at32_scratch_bank_crc_ok"):
            self.assertIn(name, DECODE)

    def test_header_has_no_kernel_apis(self):
        for token in ("i2c_", "mutex_", "dev_", "kzalloc", "jiffies"):
            self.assertNotIn(token, DECODE)

    def test_bank2_uses_a_plain_crc16(self):
        self.assertIn("at32_crc16_plain", DECODE)
        self.assertIn("0xFFFF", DECODE)
        self.assertIn("0x1021", DECODE)


class CacheContractTests(unittest.TestCase):
    def test_module_parameters(self):
        self.assertIn("module_param(map_cache_ms", DRIVER)
        self.assertIn("module_param(scratch_cache_ms", DRIVER)

    def test_map_and_scratch_are_separate(self):
        self.assertIn("AT32_BANK_MAP", DRIVER)
        self.assertIn("AT32_BANK_SCRATCH", DRIVER)
        self.assertIn("AT32_SCRATCH_STRIDE", REGS)


if __name__ == "__main__":
    unittest.main()
