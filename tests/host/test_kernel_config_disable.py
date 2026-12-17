#!/usr/bin/env python3
"""Tests for scripts/kernel-config-disable.py (Kconfig select closure)."""

import importlib.util
import pathlib
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location(
    "kernel_config_disable", ROOT / "scripts" / "kernel-config-disable.py")
mod = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(mod)


def write_kconfig(root, rel, text):
    path = pathlib.Path(root) / rel
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")


class SelectorClosureTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        root = self.tmp.name
        write_kconfig(root, "drivers/w1/Kconfig", """
menuconfig W1
	tristate "1-wire"
""")
        write_kconfig(root, "drivers/power/supply/Kconfig", """
config BATTERY_DS2780
	tristate "DS2780"
	select W1
	select W1_SLAVE_DS2780

config BOARD_WRAPPER
	tristate "wrapper"
	select BATTERY_DS2780
""")
        write_kconfig(root, "drivers/hwmon/Kconfig", """
menuconfig HWMON
	tristate "hwmon"
	default y

config SENSORS_X
	tristate "sensor x"
	select HWMON if SENSORS_X=y
""")
        # Unrelated select must not leak into the W1 closure.
        write_kconfig(root, "drivers/net/Kconfig", """
config ETHERNET_Y
	tristate "eth"
	select SOMEWHERE_ELSE
""")
        self.root = root

    def test_direct_selector(self):
        closure = mod.selector_closure(self.root, "W1")
        self.assertIn("W1", closure)
        self.assertIn("BATTERY_DS2780", closure)

    def test_transitive_selector(self):
        closure = mod.selector_closure(self.root, "W1")
        self.assertIn("BOARD_WRAPPER", closure)

    def test_unrelated_symbols_excluded(self):
        closure = mod.selector_closure(self.root, "W1")
        self.assertNotIn("ETHERNET_Y", closure)
        self.assertNotIn("HWMON", closure)
        self.assertNotIn("SENSORS_X", closure)

    def test_default_y_target_still_has_its_selectors(self):
        closure = mod.selector_closure(self.root, "HWMON")
        self.assertEqual(closure, {"HWMON", "SENSORS_X"})


if __name__ == "__main__":
    unittest.main()
