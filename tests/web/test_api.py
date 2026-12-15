#!/usr/bin/env python3
"""Hardware-free tests for the web daemon (ABI, decoding, HTTP guards)."""
import ctypes
import http.server
import importlib.util
import json
import pathlib
import threading
import unittest
from unittest import mock
import urllib.error
import urllib.request

ROOT = pathlib.Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("at32w1web", ROOT / "web" / "at32w1web.py")
web = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(web)


class AbiTests(unittest.TestCase):
    def test_struct_sizes(self):
        self.assertEqual(ctypes.sizeof(web.RawReq), 66)
        self.assertEqual(ctypes.sizeof(web.WinReq), 34)
        self.assertEqual(ctypes.sizeof(web.Ds2431Req), 9)

    def test_ioctl_numbers(self):
        def ioc(direction, nr, size):
            return (direction << 30) | (size << 16) | (ord("W") << 8) | nr
        self.assertEqual(web.IOC_RAW_XFER, ioc(3, 1, 66))
        self.assertEqual(web.IOC_DS2431_WRITE, ioc(1, 3, 9))
        self.assertEqual(web.IOC_DS2413_READ, ioc(2, 4, 1))

    def test_latches(self):
        self.assertEqual(web.decode_latches(0xF0), (0, 0))
        self.assertEqual(web.decode_latches(0xD2), (1, 0))
        self.assertEqual(web.decode_latches(0x78), (2, 0))
        self.assertEqual(web.decode_latches(0x5A), (3, 0))

    def test_health(self):
        self.assertEqual(web.decode_health(0x11), ["BUSERR", "RECOVERED"])

    def test_ds18b20_scratchpad(self):
        sp = bytes([0xBE, 0x01, 75, 70, 0x7F, 0xFF, 0x02, 0x10, 0xFE])
        d = web.decode_scratchpad(sp)
        self.assertEqual(d["th"], 75)
        self.assertEqual(d["tl"], 70)
        self.assertEqual(d["config"], 0x7F)
        self.assertEqual(d["resolution"], 12)
        self.assertTrue(d["crc_ok"])
        bad = bytearray(sp)
        bad[8] ^= 0x01
        self.assertFalse(web.decode_scratchpad(bytes(bad))["crc_ok"])


class CapabilityTests(unittest.TestCase):
    def test_capability_bits_match_manifest(self):
        manifest = json.loads((ROOT / "protocol" / "at32f421_manifest.json").read_text())
        constants = manifest["constants"]
        names = ("RAW_MAILBOX", "STRONG_PULLUP", "PARASITE", "SCRATCHPAD_BANK",
                 "RTC", "EEPROM_WRITE", "PIO", "SEARCH", "TOUCH", "400K",
                 "W1_MASTER", "FAULT_INJECT")
        for name in names:
            self.assertEqual(getattr(web, "CAP_" + name),
                             constants["AT32_CAP_" + name], name)

    def test_legacy_bridge_allows_all_caps(self):
        with mock.patch.object(web, "read_bridge_info", return_value={}):
            self.assertTrue(web.has_cap(web.CAP_RTC))
            self.assertTrue(web.has_cap(web.CAP_PIO))

    def test_bridge_caps_gate_features(self):
        with mock.patch.object(web, "read_bridge_info",
                               return_value={"caps_value": web.CAP_RTC}):
            self.assertTrue(web.has_cap(web.CAP_RTC))
            self.assertFalse(web.has_cap(web.CAP_PIO))
            self.assertFalse(web.has_cap(web.CAP_RAW_MAILBOX))


class HttpTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), web.Handler)
        cls.port = cls.httpd.server_address[1]
        cls.thread = threading.Thread(target=cls.httpd.serve_forever, daemon=True)
        cls.thread.start()

    @classmethod
    def tearDownClass(cls):
        cls.httpd.shutdown()
        cls.httpd.server_close()

    def req(self, path, data=None, headers=None):
        url = "http://127.0.0.1:%d%s" % (self.port, path)
        body = json.dumps(data).encode() if data is not None else None
        r = urllib.request.Request(url, data=body, headers=headers or {})
        try:
            with urllib.request.urlopen(r, timeout=5) as resp:
                return resp.getcode(), resp.read(), dict(resp.headers)
        except urllib.error.HTTPError as exc:
            return exc.code, exc.read(), dict(exc.headers)

    def test_page_and_system(self):
        code, body, _ = self.req("/")
        self.assertEqual(code, 200)
        self.assertIn(b"AT32F421", body)
        code, body, _ = self.req("/api/system")
        self.assertEqual(code, 200)
        self.assertIn("services", json.loads(body))

    def test_malformed_post(self):
        code, body, _ = self.req("/api/speed", {"value": "abc"},
                                 {"Content-Type": "application/json"})
        self.assertEqual(code, 400)
        self.assertIn("error", json.loads(body))

    def test_cross_origin_post(self):
        code, body, _ = self.req("/api/speed", {"value": 400},
                                 {"Content-Type": "application/json",
                                  "Origin": "http://evil.example"})
        self.assertEqual(code, 403)

    def test_w1_mode_blocks_snapshot_endpoints(self):
        headers = {"Content-Type": "application/json"}
        with mock.patch.object(web, "snapshot_mode", return_value=False):
            code, body, _ = self.req("/api/pio")
            self.assertEqual(code, 503)
            self.assertIn("w1-master", json.loads(body)["error"])
            code, body, _ = self.req("/api/raw", {"ctrl": 0, "tx": [], "rx_len": 0},
                                     headers)
            self.assertEqual(code, 503)
            self.assertIn("w1-master", json.loads(body)["error"])

    def test_unsupported_capability_returns_501(self):
        headers = {"Content-Type": "application/json"}
        with mock.patch.object(web, "has_cap", return_value=False):
            for path, body in (
                    ("/api/rtc", {"value": 123}),
                    ("/api/rescan", {}),
                    ("/api/pio", {"value": 1}),
                    ("/api/raw", {"ctrl": 0, "tx": [], "rx_len": 0}),
                    ("/api/fault", {"code": 1}),
                    ("/api/eeprom/write", {"block": 0, "data": [0] * 8}),
                    ("/api/speed", {"value": 400})):
                code, raw, _ = self.req(path, body, headers)
                self.assertEqual(code, 501, path)
                self.assertIn("not supported", json.loads(raw)["error"])
            # Input validation still wins over the capability gate.
            code, _, _ = self.req("/api/speed", {"value": "abc"}, headers)
            self.assertEqual(code, 400)

if __name__ == "__main__":
    unittest.main()
