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
        self.assertIn("version >= AT32_MAP_VERSION_MIN", REGS)
        self.assertIn("AT32_MAP_VERSION_MIN", REGS)

    def test_driver_uses_the_shared_helper(self):
        self.assertIn("at32_map_version_compatible", DRIVER)
        self.assertNotIn("REG_VERSION] >= AT32_MAP_VERSION", DRIVER)

    def test_fuse_uses_the_shared_helper(self):
        self.assertIn("at32_map_version_compatible", FUSE)
        self.assertNotIn("REG_VERSION] < AT32_MAP_VERSION", FUSE)


class IoctlContractTests(unittest.TestCase):
    def test_ioctl_validation_uses_shared_helpers(self):
        self.assertIn('#include "at32f421_ioctl_check.h"', DRIVER)
        for name in ("at32_raw_len_ok", "at32_pullup_clamp",
                     "at32_ds2431_block_ok", "at32_ds2431_window_ok",
                     "at32_ds2413_data"):
            self.assertIn(name, DRIVER)


class LifetimeContractTests(unittest.TestCase):
    def test_open_release_use_kref(self):
        self.assertIn("kref_get(&d->ref)", DRIVER)
        self.assertIn("kref_put(&d->ref, at32_free)", DRIVER)
        self.assertIn("READ_ONCE(d->dead)", DRIVER)

    def test_ioctl_drains_inflight_calls(self):
        self.assertIn("atomic_inc(&d->active)", DRIVER)
        self.assertIn("atomic_dec_and_test(&d->active)", DRIVER)
        self.assertIn("wake_up_all(&d->drain)", DRIVER)

    def test_remove_marks_dead_and_waits(self):
        self.assertIn("WRITE_ONCE(d->dead, true)", DRIVER)
        self.assertIn("wait_event_timeout(d->drain", DRIVER)
        self.assertIn("misc_deregister(&d->misc)", DRIVER)

    def test_fuse_raw_call_reopens_once(self):
        self.assertIn("ENODEV", FUSE)
        self.assertIn("ENXIO", FUSE)
        self.assertIn("raw_open_locked", FUSE)
        self.assertIn("pthread_mutex_lock(&g_fd_lock)", FUSE)


class SysfsContractTests(unittest.TestCase):
    def test_expected_attributes_exist(self):
        for attr in ("version", "bridge_id", "fw_version", "caps",
                     "dev_max", "devices", "temps", "scratchpads", "health",
                     "speed", "rtc", "selected", "pio", "raw_dev",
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


class PortabilityContractTests(unittest.TestCase):
    def test_adapter_quirks(self):
        self.assertIn("a5021,split-transfers", DRIVER)
        self.assertIn("a5021,post-stop-us", DRIVER)
        self.assertIn("rockchip,rk3x-i2c", DRIVER)
        self.assertIn("module_param(split_xfer", DRIVER)

    def test_multi_instance_has_no_global_bridge_pointer(self):
        self.assertNotIn("g_at32", DRIVER)
        self.assertIn("xa_load(&at32_raw_xa, iminor(inode))", DRIVER)
        self.assertIn("xa_store(&at32_raw_xa", DRIVER)
        self.assertIn("xa_erase(&at32_raw_xa", DRIVER)
        self.assertIn("at32f421_raw%d", DRIVER)
        self.assertIn("DEVICE_ATTR_RO(raw_dev)", DRIVER)

    def test_generic_compatible_with_fallback(self):
        self.assertIn('"a5021,1wire-bridge"', DRIVER)
        self.assertIn('"a5021,at32f421-1wire"', DRIVER)

    def test_info_page_and_capability_gating(self):
        self.assertIn("at32_info_parse", DRIVER)
        self.assertIn("AT32_BANK_INFO", DRIVER)
        self.assertIn("AT32_CAP_SCRATCHPAD_BANK", DRIVER)
        self.assertIn("at32_attr_is_visible", DRIVER)

    def test_fuse_discovers_per_instance_raw_device(self):
        self.assertIn("--raw-dev", FUSE)
        self.assertIn("raw_dev", FUSE)

    def test_w1_master_mode(self):
        self.assertIn("a5021,w1-master", DRIVER)
        self.assertIn("module_param(w1_master", DRIVER)
        self.assertIn("w1_add_master_device", DRIVER)
        self.assertIn("w1_remove_master_device", DRIVER)
        self.assertIn("w1_bus_master", DRIVER)
        self.assertIn("at32_w1_set_pullup_cb", DRIVER)
        self.assertIn("at32_set_paused", DRIVER)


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
