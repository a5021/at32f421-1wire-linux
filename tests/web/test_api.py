#!/usr/bin/env python3
"""Hardware-free tests for the web daemon (ABI, decoding, HTTP guards)."""
import ctypes
import http.server
import importlib.util
import json
import os
import pathlib
import threading
import unittest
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
        os.environ.pop("AT32WEB_TOKEN", None)
        code, body, _ = self.req("/")
        self.assertEqual(code, 200)
        self.assertIn(b"AT32F421", body)
        code, body, _ = self.req("/api/system")
        self.assertEqual(code, 200)
        self.assertIn("services", json.loads(body))

    def test_malformed_post(self):
        os.environ.pop("AT32WEB_TOKEN", None)
        code, body, _ = self.req("/api/speed", {"value": "abc"},
                                 {"Content-Type": "application/json"})
        self.assertEqual(code, 400)
        self.assertIn("error", json.loads(body))

    def test_cross_origin_post(self):
        os.environ.pop("AT32WEB_TOKEN", None)
        code, body, _ = self.req("/api/speed", {"value": 400},
                                 {"Content-Type": "application/json",
                                  "Origin": "http://evil.example"})
        self.assertEqual(code, 403)

    def test_token_flow(self):
        os.environ["AT32WEB_TOKEN"] = "secret"
        try:
            code, _, _ = self.req("/")
            self.assertEqual(code, 401)
            code, _, headers = self.req("/?token=secret")
            self.assertEqual(code, 200)
            self.assertIn("at32web_token=secret", headers.get("Set-Cookie", ""))
            code, body, _ = self.req("/api/status?token=secret")
            self.assertEqual(code, 200)
            self.assertIn("health", json.loads(body))
        finally:
            os.environ.pop("AT32WEB_TOKEN", None)


if __name__ == "__main__":
    unittest.main()
