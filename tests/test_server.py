"""
Automated integration & unit tests for LocaLeShop-PS5.

Generates real synthetic `\x7fCNT` PS4 (param.sfo + icon0.png) and PS5 (param.json)
`.pkg` files, starts the HTTP streaming server + a mock PS5 daemon, and verifies:
  - Binary PKG header, PARAM.SFO, param.json, and PNG icon extraction
  - Catalog API & static Web UI serving
  - HTTP/1.1 HEAD, full GET, 206 Partial Content Range streaming, and 416 handling
  - PS5 daemon health check and stream-install trigger payload
"""

from __future__ import annotations

import json
import os
import socket
import struct
import sys
import tempfile
import threading
import unittest
import urllib.error
import urllib.request
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "server"))

from pkg_parser import (  # noqa: E402
    ENTRY_ID_ICON0_PNG,
    ENTRY_ID_PARAM_JSON,
    ENTRY_ID_PARAM_SFO,
    PKG_MAGIC,
    SFO_MAGIC,
    parse_pkg_file,
)
from server import create_server  # noqa: E402

# Minimal valid 1x1 PNG bytes
SAMPLE_PNG = (
    b"\x89PNG\r\n\x1a\n"
    b"\x00\x00\x00\rIHDR\x00\x00\x00\x01\x00\x00\x00\x01\x08\x02\x00\x00\x00\x90wS\xde"
    b"\x00\x00\x00\x0cIDATx\x9cc\xf8\xcf\xc0\x00\x00\x03\x01\x01\x00\x18\xdd\x8d\xb0"
    b"\x00\x00\x00\x00IEND\xaeB`\x82"
)


def build_param_sfo(fields: dict) -> bytes:
    """Build a valid Sony PARAM.SFO binary blob."""
    keys = sorted(fields.keys())
    key_blob = bytearray()
    key_offsets = []
    for k in keys:
        key_offsets.append(len(key_blob))
        key_blob.extend(k.encode("utf-8") + b"\x00")
    while len(key_blob) % 4 != 0:
        key_blob.append(0)

    data_blob = bytearray()
    entries = []
    for k, k_off in zip(keys, key_offsets):
        val = fields[k]
        d_off = len(data_blob)
        if isinstance(val, int):
            raw = struct.pack("<I", val)
            fmt = 0x0404
            d_len = 4
            d_max = 4
        else:
            raw = str(val).encode("utf-8") + b"\x00"
            fmt = 0x0204
            d_len = len(raw)
            d_max = (d_len + 3) & ~3
            raw = raw.ljust(d_max, b"\x00")
        data_blob.extend(raw)
        entries.append((k_off, fmt, d_len, d_max, d_off))

    header_size = 20
    index_size = 16 * len(entries)
    key_table_offset = header_size + index_size
    data_table_offset = key_table_offset + len(key_blob)

    out = bytearray()
    out.extend(SFO_MAGIC)
    out.extend(struct.pack("<IIII", 0x00000101, key_table_offset, data_table_offset, len(entries)))
    for k_off, fmt, d_len, d_max, d_off in entries:
        out.extend(struct.pack("<HHIII", k_off, fmt, d_len, d_max, d_off))
    out.extend(key_blob)
    out.extend(data_blob)
    return bytes(out)


def build_synthetic_pkg(path: Path, content_id: str, blobs: list[tuple[int, bytes]], pad_bytes: int = 0) -> None:
    """Write a valid `\x7fCNT` PKG file with the given entry blobs."""
    header_size = 0x100
    table_offset = header_size
    entry_count = len(blobs)
    data_start = table_offset + entry_count * 32

    header = bytearray(header_size)
    header[0:4] = PKG_MAGIC
    struct.pack_into(">I", header, 0x10, entry_count)
    struct.pack_into(">I", header, 0x18, table_offset)
    cid_bytes = content_id.encode("ascii")[:36]
    header[0x40 : 0x40 + len(cid_bytes)] = cid_bytes

    table = bytearray()
    payload = bytearray()
    cur_off = data_start
    for eid, blob in blobs:
        table.extend(struct.pack(">IIIIII", eid, 0, 0, 0, cur_off, len(blob)))
        table.extend(b"\x00" * 8)  # padding to 32 bytes per entry
        payload.extend(blob)
        cur_off += len(blob)

    if pad_bytes > 0:
        payload.extend(os.urandom(pad_bytes))

    path.write_bytes(bytes(header) + bytes(table) + bytes(payload))


class MockPS5DaemonHandler(BaseHTTPRequestHandler):
    received_installs: list[dict] = []
    received_open_ui: list[dict] = []

    def log_message(self, format, *args):
        pass

    def do_GET(self):
        if self.path == "/health":
            body = json.dumps({"ok": True, "service": "mock-localeshop-ps5-daemon"}).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        if self.path == "/status":
            body = json.dumps({"ok": True, "state": "idle", "last_rc": 0}).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        self.send_response(404)
        self.end_headers()

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        data = json.loads(self.rfile.read(length).decode("utf-8")) if length else {}
        if self.path == "/install":
            self.__class__.received_installs.append(data)
            body = json.dumps({"ok": True, "rc": 0, "content_id": data.get("content_id", "")}).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        if self.path == "/open-ui":
            self.__class__.received_open_ui.append(data)
            body = json.dumps({"ok": True, "message": "Launched"}).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        if self.path == "/installed":
            tids = data.get("title_ids", [])
            installed = [t for t in tids if str(t).upper() == "CUSA12345"]
            body = json.dumps({"ok": True, "installed": installed}).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        self.send_response(404)
        self.end_headers()


class LocaLeShopTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmpdir = tempfile.TemporaryDirectory()
        self.pkg_dir = Path(self.tmpdir.name) / "pkgs"
        self.pkg_dir.mkdir()

        # 1. Synthetic PS4 Homebrew / Game PKG with PARAM.SFO + icon0.png
        self.ps4_pkg = self.pkg_dir / "AstroHomebrew.pkg"
        sfo = build_param_sfo(
            {
                "TITLE": "Astro Homebrew Demo",
                "TITLE_ID": "CUSA12345",
                "CONTENT_ID": "UP0001-CUSA12345_00-ASTRODEMO0000001",
                "APP_VER": "01.05",
                "SYSTEM_VER": 0x09000000,
                "CATEGORY": "gd",
            }
        )
        build_synthetic_pkg(
            self.ps4_pkg,
            "UP0001-CUSA12345_00-ASTRODEMO0000001",
            [(ENTRY_ID_PARAM_SFO, sfo), (ENTRY_ID_ICON0_PNG, SAMPLE_PNG)],
            pad_bytes=65536,
        )

        # 2. Synthetic PS5 PKG with param.json
        self.ps5_pkg = self.pkg_dir / "PS5Utility.pkg"
        pjson = json.dumps(
            {
                "titleId": "PPSA99999",
                "contentId": "UP9000-PPSA99999_00-PS5UTILITY000001",
                "contentVersion": "02.000.000",
                "applicationCategoryType": "homebrew",
                "localizedParameters": {
                    "defaultLanguage": "en-US",
                    "en-US": {"titleName": "PS5 Native Utility"},
                },
            }
        ).encode("utf-8")
        build_synthetic_pkg(
            self.ps5_pkg,
            "UP9000-PPSA99999_00-PS5UTILITY000001",
            [(ENTRY_ID_PARAM_JSON, pjson)],
            pad_bytes=4096,
        )

        # Start mock PS5 daemon
        MockPS5DaemonHandler.received_installs = []
        MockPS5DaemonHandler.received_open_ui = []
        self.mock_ps5 = HTTPServer(("127.0.0.1", 0), MockPS5DaemonHandler)
        self.mock_ps5_port = self.mock_ps5.server_port
        self.mock_ps5_thread = threading.Thread(target=self.mock_ps5.serve_forever, daemon=True)
        self.mock_ps5_thread.start()

        # Start LocaLeShop server on ephemeral port (with ephemeral UDP discovery port)
        cfg_path = Path(self.tmpdir.name) / "config.json"
        self.srv = create_server(
            host="127.0.0.1",
            port=0,
            directories=[str(self.pkg_dir)],
            ps5_ip="127.0.0.1",
            config_path=cfg_path,
            discovery_port=0,
        )
        self.srv.app_state.update_config({"daemon_port": self.mock_ps5_port})
        self.port = self.srv.server_port
        self.base = f"http://127.0.0.1:{self.port}"
        self.srv_thread = threading.Thread(target=self.srv.serve_forever, daemon=True)
        self.srv_thread.start()

    def tearDown(self) -> None:
        self.srv.shutdown()
        self.srv.server_close()
        self.mock_ps5.shutdown()
        self.mock_ps5.server_close()
        self.tmpdir.cleanup()

    def test_pkg_parser_sfo_and_json(self) -> None:
        ps4 = parse_pkg_file(str(self.ps4_pkg))
        self.assertEqual(ps4.title, "Astro Homebrew Demo")
        self.assertEqual(ps4.title_id, "CUSA12345")
        self.assertEqual(ps4.app_version, "01.05")
        self.assertEqual(ps4.system_version, "9.00")
        self.assertEqual(ps4.region, "USA")
        self.assertTrue(ps4.has_icon)

        ps5 = parse_pkg_file(str(self.ps5_pkg))
        self.assertEqual(ps5.title, "PS5 Native Utility")
        self.assertEqual(ps5.title_id, "PPSA99999")
        self.assertEqual(ps5.platform, "PS5")
        self.assertEqual(ps5.category, "Homebrew")

    def test_web_ui_and_catalog_api(self) -> None:
        with urllib.request.urlopen(f"{self.base}/") as resp:
            self.assertEqual(resp.status, 200)
            html = resp.read().decode("utf-8")
            self.assertIn("LocaLeShop", html)

        with urllib.request.urlopen(f"{self.base}/api/catalog") as resp:
            data = json.loads(resp.read().decode("utf-8"))
            self.assertTrue(data["ok"])
            self.assertEqual(data["count"], 2)
            self.assertTrue(data["installed_known"])
            self.assertIn("version", data)
            titles = {i["title"] for i in data["items"]}
            self.assertEqual(titles, {"Astro Homebrew Demo", "PS5 Native Utility"})

            astro = next(i for i in data["items"] if i["title_id"] == "CUSA12345")
            ps5_util = next(i for i in data["items"] if i["title_id"] == "PPSA99999")
            self.assertTrue(astro["installed"])
            self.assertFalse(ps5_util["installed"])
            with urllib.request.urlopen(f"{self.base}{astro['icon_url']}") as icon_resp:
                self.assertEqual(icon_resp.status, 200)
                self.assertEqual(icon_resp.read(), SAMPLE_PNG)

    def test_http_range_streaming(self) -> None:
        with urllib.request.urlopen(f"{self.base}/api/catalog") as resp:
            items = json.loads(resp.read().decode("utf-8"))["items"]
        astro = next(i for i in items if i["title_id"] == "CUSA12345")
        url = f"{self.base}{astro['download_path']}"
        raw_bytes = self.ps4_pkg.read_bytes()

        # HEAD check
        head_req = urllib.request.Request(url, method="HEAD")
        with urllib.request.urlopen(head_req) as resp:
            self.assertEqual(resp.status, 200)
            self.assertEqual(resp.headers.get("Accept-Ranges"), "bytes")
            self.assertEqual(int(resp.headers.get("Content-Length")), len(raw_bytes))

        # 206 Partial Content check
        range_req = urllib.request.Request(url, headers={"Range": "bytes=1024-4095"})
        with urllib.request.urlopen(range_req) as resp:
            self.assertEqual(resp.status, 206)
            self.assertEqual(
                resp.headers.get("Content-Range"),
                f"bytes 1024-4095/{len(raw_bytes)}",
            )
            chunk = resp.read()
            self.assertEqual(chunk, raw_bytes[1024:4096])

        # 416 Range Not Satisfiable check
        bad_req = urllib.request.Request(url, headers={"Range": "bytes=999999999-"})
        with self.assertRaises(urllib.error.HTTPError) as ctx:
            urllib.request.urlopen(bad_req)
        self.assertEqual(ctx.exception.code, 416)

    def test_ps5_status_and_install_trigger(self) -> None:
        with urllib.request.urlopen(f"{self.base}/api/ps5/status") as resp:
            status = json.loads(resp.read().decode("utf-8"))
            self.assertTrue(status["online"])
            self.assertEqual(status["backend"], "localeshop-daemon")

        with urllib.request.urlopen(f"{self.base}/api/catalog") as resp:
            items = json.loads(resp.read().decode("utf-8"))["items"]
        astro = next(i for i in items if i["title_id"] == "CUSA12345")

        req = urllib.request.Request(
            f"{self.base}/api/ps5/install",
            data=json.dumps({"pkg_id": astro["id"]}).encode("utf-8"),
            headers={"Content-Type": "application/json"},
            method="POST",
        )
        with urllib.request.urlopen(req) as resp:
            res = json.loads(resp.read().decode("utf-8"))
            self.assertTrue(res["ok"])
            self.assertEqual(len(MockPS5DaemonHandler.received_installs), 1)
            sent = MockPS5DaemonHandler.received_installs[0]
            self.assertEqual(sent["title"], "Astro Homebrew Demo")
            self.assertIn(f"/pkg/{astro['id']}/AstroHomebrew.pkg", sent["url"])

        # Open UI on PS5 endpoint check
        open_req = urllib.request.Request(
            f"{self.base}/api/ps5/open-ui",
            data=b"{}",
            headers={"Content-Type": "application/json"},
            method="POST",
        )
        with urllib.request.urlopen(open_req) as resp:
            res = json.loads(resp.read().decode("utf-8"))
            self.assertTrue(res["ok"])
            self.assertEqual(len(MockPS5DaemonHandler.received_open_ui), 1)
            self.assertIn("?tv=1", MockPS5DaemonHandler.received_open_ui[0]["url"])

    def test_udp_lan_discovery_beacon(self) -> None:
        self.assertIsNotNone(self.srv.discovery)
        udp_port = self.srv.discovery.bound_port
        self.assertGreater(udp_port, 0)

        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
            sock.settimeout(2.0)
            sock.sendto(b"LOCALESHOP_DISCOVER_V1", ("127.0.0.1", udp_port))
            raw, _addr = sock.recvfrom(2048)
            info = json.loads(raw.decode("utf-8"))
            self.assertEqual(info["service"], "localeshop-server")
            self.assertEqual(info["port"], self.port)
            self.assertEqual(info["pkg_count"], 2)


if __name__ == "__main__":
    unittest.main(verbosity=2)
