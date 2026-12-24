"""
LocaLeShop-PS5 — Local Network PKG Catalog & HTTP Range Streaming Server.

Features:
  - Scans one or more local directories for PS4/PS5 `.pkg` files
  - Serves a sleek eShop-style Web UI (PC, phone, and PS5 browser/controller friendly)
  - Full HTTP/1.1 Range (206 Partial Content) + HEAD streaming for PS5 `libSceAppInstUtil`
  - Live transfer telemetry (speed in MB/s, bytes streamed, progress %)
  - Triggers stream-installs on PS5 via LocaLeShop PS5 Payload Daemon or etaHEN DPI v2
  - One-click ELF payload sender to PS5 `elfldr` (port 9021)

Usage:
  python server.py --dir "D:\\PS5_PKGs" --ps5 192.168.1.50 --port 8095
"""

from __future__ import annotations

import argparse
import json
import mimetypes
import os
import re
import socket
import threading
import time
import urllib.parse
from dataclasses import dataclass, field
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

from pkg_parser import PkgMetadata, extract_pkg_blob, format_bytes, scan_directories
from ps5_client import (
    PS5ClientError,
    check_ps5_status,
    detect_lan_ip,
    fetch_installed_title_ids,
    install_media_tile_on_ps5,
    open_ui_on_ps5,
    push_elf_payload,
    trigger_pkg_install,
)

LOCALESHOP_VERSION = "2.1.2"
BASE_DIR = Path(__file__).resolve().parent
WEB_DIR = BASE_DIR / "web"
DEFAULT_CONFIG_PATH = Path(os.environ.get("LOCALESHOP_CONFIG", str(BASE_DIR / "config.json")))
DEFAULT_ELF_PATH = BASE_DIR.parent / "ps5-payload" / "build" / "localeshop-daemon.elf"
DEFAULT_BROWSER_ELF_PATH = BASE_DIR.parent / "ps5-payload" / "build" / "localeshop-browser.elf"

STREAM_CHUNK_SIZE = 1024 * 1024  # 1 MiB streaming buffer for high-speed LAN transfers
RANGE_RE = re.compile(r"^bytes=(\d*)-(\d*)$")
DISCOVERY_PORT = 12811
DISCOVERY_MAGIC = b"LOCALESHOP_DISCOVER_V1"


@dataclass
class ActiveTransfer:
    transfer_id: str
    pkg_id: str
    title: str
    filename: str
    client_ip: str
    total_bytes: int
    range_start: int
    range_end: int
    bytes_sent: int = 0
    started_at: float = field(default_factory=time.time)
    updated_at: float = field(default_factory=time.time)
    done: bool = False

    def to_dict(self) -> Dict[str, Any]:
        elapsed = max(self.updated_at - self.started_at, 0.001)
        speed_bps = self.bytes_sent / elapsed
        expected = max(self.range_end - self.range_start + 1, 1)
        pct = min(100.0, (self.bytes_sent / expected) * 100.0)
        return {
            "transfer_id": self.transfer_id,
            "pkg_id": self.pkg_id,
            "title": self.title,
            "filename": self.filename,
            "client_ip": self.client_ip,
            "total_bytes": self.total_bytes,
            "range_start": self.range_start,
            "range_end": self.range_end,
            "bytes_sent": self.bytes_sent,
            "bytes_sent_human": format_bytes(self.bytes_sent),
            "expected_bytes": expected,
            "speed_mbps": round(speed_bps / (1024 * 1024), 2),
            "progress_pct": round(pct, 1),
            "done": self.done,
            "updated_at": self.updated_at,
        }


class AppState:
    """Thread-safe shared state for catalog, config, and active HTTP transfers."""

    def __init__(self, config_path: Path = DEFAULT_CONFIG_PATH) -> None:
        self.config_path = config_path
        self.lock = threading.RLock()
        self.config: Dict[str, Any] = self._load_config()
        self.catalog: Dict[str, PkgMetadata] = {}
        self.catalog_order: List[str] = []
        self.last_scan: float = 0.0
        self.transfers: Dict[str, ActiveTransfer] = {}
        self._transfer_seq: int = 0

    def _default_config(self) -> Dict[str, Any]:
        default_pkg_dir = str((BASE_DIR.parent / "pkgs").resolve())
        return {
            "directories": [default_pkg_dir],
            "ps5_ip": "",
            "daemon_port": 12810,
            "dpi_port": 12800,
            "elfldr_port": 9021,
            "backend": "localeshop-daemon",
            "host_ip_override": "",
            "port": 8095,
            "daemon_elf_path": str(DEFAULT_ELF_PATH),
        }

    def _load_config(self) -> Dict[str, Any]:
        cfg = self._default_config()
        if self.config_path.exists():
            try:
                loaded = json.loads(self.config_path.read_text(encoding="utf-8"))
                if isinstance(loaded, dict):
                    cfg.update(loaded)
            except (OSError, ValueError):
                pass
        return cfg

    def save_config(self) -> None:
        with self.lock:
            self.config_path.parent.mkdir(parents=True, exist_ok=True)
            self.config_path.write_text(
                json.dumps(self.config, indent=2), encoding="utf-8"
            )

    def update_config(self, updates: Dict[str, Any]) -> Dict[str, Any]:
        allowed_keys = {
            "directories",
            "ps5_ip",
            "daemon_port",
            "dpi_port",
            "elfldr_port",
            "backend",
            "host_ip_override",
            "daemon_elf_path",
        }
        rescan_needed = False
        with self.lock:
            for k, v in updates.items():
                if k not in allowed_keys:
                    continue
                if k == "directories":
                    if isinstance(v, list):
                        cleaned = [str(d).strip() for d in v if str(d).strip()]
                        if cleaned != self.config.get("directories"):
                            self.config["directories"] = cleaned
                            rescan_needed = True
                elif k in ("daemon_port", "dpi_port", "elfldr_port"):
                    self.config[k] = int(v)
                else:
                    self.config[k] = str(v).strip()
            self.save_config()
        if rescan_needed:
            self.rescan()
        return self.get_config()

    def get_config(self) -> Dict[str, Any]:
        with self.lock:
            cfg = dict(self.config)
            cfg["mode"] = "server"
            cfg["version"] = LOCALESHOP_VERSION
            cfg["detected_lan_ip"] = (
                cfg.get("host_ip_override")
                or detect_lan_ip(cfg.get("ps5_ip", ""))
            )
            return cfg

    def rescan(self) -> int:
        with self.lock:
            dirs = list(self.config.get("directories", []))
        items = scan_directories(dirs)
        with self.lock:
            self.catalog = {item.id: item for item in items}
            self.catalog_order = [item.id for item in items]
            self.last_scan = time.time()
            return len(items)

    def list_catalog(self) -> List[Dict[str, Any]]:
        with self.lock:
            return [self.catalog[pid].to_public_dict() for pid in self.catalog_order if pid in self.catalog]

    def get_pkg(self, pkg_id: str) -> Optional[PkgMetadata]:
        with self.lock:
            return self.catalog.get(pkg_id)

    def start_transfer(
        self,
        pkg: PkgMetadata,
        client_ip: str,
        range_start: int,
        range_end: int,
    ) -> ActiveTransfer:
        with self.lock:
            self._transfer_seq += 1
            tid = f"tx-{self._transfer_seq}"
            tx = ActiveTransfer(
                transfer_id=tid,
                pkg_id=pkg.id,
                title=pkg.title,
                filename=pkg.filename,
                client_ip=client_ip,
                total_bytes=pkg.size_bytes,
                range_start=range_start,
                range_end=range_end,
            )
            self.transfers[tid] = tx
            self._prune_old_transfers()
            return tx

    def update_transfer(self, tid: str, sent_delta: int) -> None:
        with self.lock:
            tx = self.transfers.get(tid)
            if tx:
                tx.bytes_sent += sent_delta
                tx.updated_at = time.time()

    def finish_transfer(self, tid: str) -> None:
        with self.lock:
            tx = self.transfers.get(tid)
            if tx:
                tx.done = True
                tx.updated_at = time.time()

    def list_transfers(self) -> List[Dict[str, Any]]:
        with self.lock:
            self._prune_old_transfers()
            ordered = sorted(
                self.transfers.values(),
                key=lambda t: (t.done, -t.updated_at),
            )
            return [t.to_dict() for t in ordered]

    def _prune_old_transfers(self) -> None:
        now = time.time()
        expired = [
            tid
            for tid, tx in self.transfers.items()
            if tx.done and (now - tx.updated_at) > 30.0
        ]
        for tid in expired:
            self.transfers.pop(tid, None)


def parse_range_header(range_header: str, file_size: int) -> Optional[Tuple[int, int]]:
    """Parse an HTTP `Range: bytes=start-end` header. Returns (start, end) inclusive."""
    if not range_header:
        return None
    m = RANGE_RE.match(range_header.strip())
    if not m:
        return None
    start_s, end_s = m.groups()
    if not start_s and not end_s:
        return None
    if not start_s:
        # Suffix range: bytes=-500
        suffix = int(end_s)
        if suffix <= 0:
            return None
        start = max(file_size - suffix, 0)
        end = file_size - 1
    else:
        start = int(start_s)
        end = int(end_s) if end_s else file_size - 1
    if start >= file_size or end < start:
        return None
    end = min(end, file_size - 1)
    return start, end


class LocaLeShopHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    state: AppState  # attached on server subclass

    def log_message(self, format: str, *args: Any) -> None:
        # Suppress noisy 1-second UI poll logs so PS5 requests stand out clearly
        msg = format % args
        if "/api/transfers" in msg or "/api/ps5/status" in msg:
            return
        print(f"[HTTP] {self.address_string()} - {msg}")

    # ---- Helpers ----
    def _send_json(self, data: Any, status: int = HTTPStatus.OK) -> None:
        body = json.dumps(data).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("Access-Control-Allow-Origin", "*")
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def _send_bytes(
        self,
        data: bytes,
        content_type: str,
        status: int = HTTPStatus.OK,
        cache_control: str = "public, max-age=3600",
    ) -> None:
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", cache_control)
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(data)

    def _read_json_body(self) -> Dict[str, Any]:
        length = int(self.headers.get("Content-Length", "0") or "0")
        if length <= 0:
            return {}
        raw = self.rfile.read(min(length, 2 * 1024 * 1024))
        try:
            obj = json.loads(raw.decode("utf-8"))
            return obj if isinstance(obj, dict) else {}
        except ValueError:
            return {}

    # ---- HTTP Verbs ----
    def do_OPTIONS(self) -> None:
        self.send_response(HTTPStatus.NO_CONTENT)
        self.send_header("Access-Control-Allow-Origin", "*")
        self.send_header("Access-Control-Allow-Methods", "GET, POST, HEAD, OPTIONS")
        self.send_header("Access-Control-Allow-Headers", "Content-Type, Range")
        self.send_header("Content-Length", "0")
        self.end_headers()

    def do_HEAD(self) -> None:
        self._handle_get_or_head(head_only=True)

    def do_GET(self) -> None:
        self._handle_get_or_head(head_only=False)

    def do_POST(self) -> None:
        parsed = urllib.parse.urlparse(self.path)
        path = parsed.path
        state: AppState = self.server.app_state  # type: ignore[attr-defined]

        if path == "/api/rescan":
            count = state.rescan()
            self._send_json({"ok": True, "count": count, "last_scan": state.last_scan})
            return

        if path == "/api/config":
            body = self._read_json_body()
            cfg = state.update_config(body)
            self._send_json({"ok": True, "config": cfg})
            return

        if path == "/api/ps5/install":
            body = self._read_json_body()
            pkg_id = str(body.get("pkg_id", "")).strip()
            pkg = state.get_pkg(pkg_id)
            if not pkg:
                self._send_json({"ok": False, "error": "Package not found"}, HTTPStatus.NOT_FOUND)
                return

            cfg = state.get_config()
            lan_ip = cfg.get("detected_lan_ip") or detect_lan_ip(cfg.get("ps5_ip", ""))
            port = self.server.server_port
            encoded_name = urllib.parse.quote(pkg.filename)
            pkg_url = f"http://{lan_ip}:{port}/pkg/{pkg.id}/{encoded_name}"
            icon_url = f"http://{lan_ip}:{port}/api/icon/{pkg.id}" if pkg.has_icon else ""

            # If browsing directly from the PS5 and ps5_ip isn't configured yet, target the caller
            target_ps5_ip = cfg.get("ps5_ip", "").strip()
            if not target_ps5_ip and self.client_address[0] not in ("127.0.0.1", "::1"):
                target_ps5_ip = self.client_address[0]

            print(f"[PS5] Triggering install -> {target_ps5_ip}:{cfg.get('daemon_port', 12810)} | URL: {pkg_url}")
            try:
                res = trigger_pkg_install(
                    ps5_ip=target_ps5_ip,
                    pkg_url=pkg_url,
                    title=pkg.title,
                    content_id=pkg.content_id,
                    icon_url=icon_url,
                    daemon_port=int(cfg.get("daemon_port", 12810)),
                    backend=cfg.get("backend", "localeshop-daemon"),
                    dpi_port=int(cfg.get("dpi_port", 12800)),
                    timeout=30.0,
                )
                self._send_json({"ok": True, "result": res, "pkg_url": pkg_url})
            except PS5ClientError as exc:
                print(f"[PS5] Install trigger error: {exc}")
                self._send_json({"ok": False, "error": str(exc), "pkg_url": pkg_url}, HTTPStatus.BAD_GATEWAY)
            return

        if path == "/api/ps5/open-ui":
            cfg = state.get_config()
            lan_ip = cfg.get("detected_lan_ip") or detect_lan_ip(cfg.get("ps5_ip", ""))
            port = self.server.server_port
            ui_url = f"http://{lan_ip}:{port}/?tv=1"
            print(f"[PS5] Launching Web UI on PS5 ({cfg.get('ps5_ip')}) -> {ui_url}")
            try:
                res = open_ui_on_ps5(
                    ps5_ip=cfg.get("ps5_ip", ""),
                    ui_url=ui_url,
                    daemon_port=int(cfg.get("daemon_port", 12810)),
                    browser_elf_path=str(DEFAULT_BROWSER_ELF_PATH),
                    elfldr_port=int(cfg.get("elfldr_port", 9021)),
                )
                self._send_json({"ok": True, "result": res, "ui_url": ui_url})
            except PS5ClientError as exc:
                print(f"[PS5] Open UI error: {exc}")
                self._send_json({"ok": False, "error": str(exc)}, HTTPStatus.BAD_GATEWAY)
            return

        if path == "/api/ps5/push-payload":
            body = self._read_json_body()
            cfg = state.get_config()
            elf_path = str(body.get("elf_path") or cfg.get("daemon_elf_path") or DEFAULT_ELF_PATH)
            lan_ip = cfg.get("detected_lan_ip") or detect_lan_ip(cfg.get("ps5_ip", ""))
            server_url = f"http://{lan_ip}:{self.server.server_port}/"
            try:
                res = push_elf_payload(
                    ps5_ip=cfg.get("ps5_ip", ""),
                    elf_path=elf_path,
                    elfldr_port=int(cfg.get("elfldr_port", 9021)),
                    daemon_port=int(cfg.get("daemon_port", 12810)),
                )
                # Automatically configure the PS5 Media-tab icon with this server's LAN URL
                try:
                    tile_res = install_media_tile_on_ps5(
                        ps5_ip=cfg.get("ps5_ip", ""),
                        server_url=server_url,
                        daemon_port=int(cfg.get("daemon_port", 12810)),
                        wait_seconds=6.0,
                    )
                    res["media_tile"] = tile_res
                except PS5ClientError as tile_exc:
                    res["media_tile_warning"] = str(tile_exc)
                self._send_json({"ok": True, "result": res})
            except PS5ClientError as exc:
                self._send_json({"ok": False, "error": str(exc)}, HTTPStatus.BAD_GATEWAY)
            return

        self._send_json({"ok": False, "error": "Unknown endpoint"}, HTTPStatus.NOT_FOUND)

    def _handle_get_or_head(self, head_only: bool) -> None:
        parsed = urllib.parse.urlparse(self.path)
        path = parsed.path
        state: AppState = self.server.app_state  # type: ignore[attr-defined]

        # ---- API routes ----
        if path == "/api/catalog":
            cfg = state.get_config()
            lan_ip = cfg.get("detected_lan_ip", "127.0.0.1")
            port = self.server.server_port
            items = state.list_catalog()

            installed_set = None
            if cfg.get("backend", "localeshop-daemon") == "localeshop-daemon" and cfg.get("ps5_ip"):
                installed_set = fetch_installed_title_ids(
                    ps5_ip=cfg.get("ps5_ip", ""),
                    title_ids=[i.get("title_id", "") for i in items if i.get("title_id")],
                    daemon_port=int(cfg.get("daemon_port", 12810)),
                    timeout=1.5,
                )

            for item in items:
                item["stream_url"] = (
                    f"http://{lan_ip}:{port}/pkg/{item['id']}/"
                    f"{urllib.parse.quote(item['filename'])}"
                )
                tid = (item.get("title_id") or "").upper()
                if installed_set is not None and tid:
                    item["installed"] = tid in installed_set
                else:
                    item["installed"] = None

            self._send_json(
                {
                    "ok": True,
                    "mode": "server",
                    "version": LOCALESHOP_VERSION,
                    "installed_known": installed_set is not None,
                    "count": len(items),
                    "last_scan": state.last_scan,
                    "server_url": f"http://{lan_ip}:{port}",
                    "items": items,
                }
            )
            return

        if path == "/api/config":
            self._send_json({"ok": True, "config": state.get_config()})
            return

        if path == "/api/ps5/status":
            cfg = state.get_config()
            status = check_ps5_status(
                ps5_ip=cfg.get("ps5_ip", ""),
                daemon_port=int(cfg.get("daemon_port", 12810)),
                backend=cfg.get("backend", "localeshop-daemon"),
                dpi_port=int(cfg.get("dpi_port", 12800)),
            )
            self._send_json({"ok": True, **status})
            return

        if path == "/api/transfers":
            self._send_json({"ok": True, "transfers": state.list_transfers()})
            return

        if path.startswith("/api/icon/"):
            pkg_id = path[len("/api/icon/"):].strip("/")
            pkg = state.get_pkg(pkg_id)
            if not pkg or not pkg.has_icon:
                self._send_json({"ok": False, "error": "Icon not available"}, HTTPStatus.NOT_FOUND)
                return
            blob = extract_pkg_blob(pkg.filepath, pkg.icon_offset, pkg.icon_size)
            ctype = "image/jpeg" if blob.startswith(b"\xff\xd8\xff") else "image/png"
            self._send_bytes(blob, ctype)
            return

        if path.startswith("/api/banner/"):
            pkg_id = path[len("/api/banner/"):].strip("/")
            pkg = state.get_pkg(pkg_id)
            if not pkg or not pkg.has_banner:
                self._send_json({"ok": False, "error": "Banner not available"}, HTTPStatus.NOT_FOUND)
                return
            blob = extract_pkg_blob(pkg.filepath, pkg.banner_offset, pkg.banner_size)
            ctype = "image/jpeg" if blob.startswith(b"\xff\xd8\xff") else "image/png"
            self._send_bytes(blob, ctype)
            return

        # ---- Raw PKG Streaming (Range / 206 Partial Content) ----
        if path.startswith("/pkg/"):
            parts = path[len("/pkg/"):].split("/", 1)
            pkg_id = parts[0]
            pkg = state.get_pkg(pkg_id)
            if not pkg or not os.path.isfile(pkg.filepath):
                self._send_json({"ok": False, "error": "PKG file not found"}, HTTPStatus.NOT_FOUND)
                return
            self._stream_pkg(pkg, head_only=head_only)
            return

        # ---- Static Web UI ----
        self._serve_static(path, head_only=head_only)

    def _stream_pkg(self, pkg: PkgMetadata, head_only: bool) -> None:
        state: AppState = self.server.app_state  # type: ignore[attr-defined]
        file_size = os.path.getsize(pkg.filepath)
        range_hdr = self.headers.get("Range")

        if range_hdr:
            parsed_range = parse_range_header(range_hdr, file_size)
            if parsed_range is None:
                self.send_response(HTTPStatus.REQUESTED_RANGE_NOT_SATISFIABLE)
                self.send_header("Content-Range", f"bytes */{file_size}")
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            start, end = parsed_range
            status = HTTPStatus.PARTIAL_CONTENT
        else:
            start, end = 0, max(file_size - 1, 0)
            status = HTTPStatus.OK

        content_length = (end - start + 1) if file_size > 0 else 0

        self.send_response(status)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("Content-Length", str(content_length))
        self.send_header(
            "Content-Disposition", f'attachment; filename="{pkg.filename}"'
        )
        if status == HTTPStatus.PARTIAL_CONTENT:
            self.send_header("Content-Range", f"bytes {start}-{end}/{file_size}")
        self.end_headers()

        if head_only or content_length == 0:
            return

        tx = state.start_transfer(pkg, self.client_address[0], start, end)
        remaining = content_length
        try:
            with open(pkg.filepath, "rb") as f:
                f.seek(start)
                while remaining > 0:
                    chunk = f.read(min(STREAM_CHUNK_SIZE, remaining))
                    if not chunk:
                        break
                    self.wfile.write(chunk)
                    remaining -= len(chunk)
                    state.update_transfer(tx.transfer_id, len(chunk))
        except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
            # PS5 libSceAppInstUtil frequently opens probe connections and closes early
            pass
        finally:
            state.finish_transfer(tx.transfer_id)

    def _serve_static(self, url_path: str, head_only: bool) -> None:
        rel = "index.html" if url_path in ("", "/") else url_path.lstrip("/")
        target = (WEB_DIR / rel).resolve()
        try:
            target.relative_to(WEB_DIR.resolve())
        except ValueError:
            self._send_json({"ok": False, "error": "Forbidden"}, HTTPStatus.FORBIDDEN)
            return

        if not target.exists() or not target.is_file():
            self._send_json({"ok": False, "error": "Not Found"}, HTTPStatus.NOT_FOUND)
            return

        ctype, _ = mimetypes.guess_type(str(target))
        data = target.read_bytes()
        self._send_bytes(
            data,
            ctype or "application/octet-stream",
            cache_control="no-store, no-cache, must-revalidate, max-age=0",
        )


class DiscoveryResponder:
    """UDP LAN discovery responder so the standalone PS5 payload can auto-find this server."""

    def __init__(self, app_state: AppState, http_port: int, udp_port: int = DISCOVERY_PORT) -> None:
        self.app_state = app_state
        self.http_port = http_port
        self.udp_port = udp_port
        self._stop = threading.Event()
        self._sock: Optional[socket.socket] = None
        self._thread: Optional[threading.Thread] = None
        self.bound_port: int = 0

    def start(self) -> bool:
        try:
            sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            sock.bind(("0.0.0.0", self.udp_port))
            sock.settimeout(0.5)
            self._sock = sock
            self.bound_port = sock.getsockname()[1]
        except OSError as exc:
            print(f"[Discovery] UDP port {self.udp_port} unavailable ({exc}); LAN auto-discovery disabled")
            return False

        self._thread = threading.Thread(target=self._run, name="localeshop-discovery", daemon=True)
        self._thread.start()
        return True

    def _run(self) -> None:
        assert self._sock is not None
        hostname = socket.gethostname()
        while not self._stop.is_set():
            try:
                data, addr = self._sock.recvfrom(1024)
            except socket.timeout:
                continue
            except OSError:
                break

            if not data or DISCOVERY_MAGIC not in data:
                continue

            cfg = self.app_state.get_config()
            lan_ip = cfg.get("host_ip_override") or detect_lan_ip(addr[0])
            with self.app_state.lock:
                pkg_count = len(self.app_state.catalog)

            reply = json.dumps(
                {
                    "service": "localeshop-server",
                    "version": LOCALESHOP_VERSION,
                    "host": lan_ip,
                    "port": self.http_port,
                    "name": hostname,
                    "pkg_count": pkg_count,
                }
            ).encode("utf-8")
            try:
                self._sock.sendto(reply, addr)
            except OSError:
                pass

    def stop(self) -> None:
        self._stop.set()
        if self._sock:
            try:
                self._sock.close()
            except OSError:
                pass
            self._sock = None


class LocaLeShopServer(ThreadingHTTPServer):
    allow_reuse_address = True
    daemon_threads = True

    def __init__(
        self,
        server_address: Tuple[str, int],
        app_state: AppState,
        discovery_port: Optional[int] = DISCOVERY_PORT,
    ) -> None:
        self.app_state = app_state
        self.discovery: Optional[DiscoveryResponder] = None
        super().__init__(server_address, LocaLeShopHandler)
        if discovery_port is not None:
            resp = DiscoveryResponder(app_state, self.server_port, udp_port=discovery_port)
            if resp.start():
                self.discovery = resp

    def server_close(self) -> None:
        if self.discovery:
            self.discovery.stop()
            self.discovery = None
        super().server_close()


def create_server(
    host: str = "0.0.0.0",
    port: int = 8095,
    directories: Optional[List[str]] = None,
    ps5_ip: Optional[str] = None,
    config_path: Path = DEFAULT_CONFIG_PATH,
    discovery_port: Optional[int] = DISCOVERY_PORT,
) -> LocaLeShopServer:
    state = AppState(config_path=config_path)
    updates: Dict[str, Any] = {}
    if directories:
        updates["directories"] = directories
    if ps5_ip is not None:
        updates["ps5_ip"] = ps5_ip
    if updates:
        state.update_config(updates)
    state.rescan()
    return LocaLeShopServer((host, port), state, discovery_port=discovery_port)


def main() -> None:
    parser = argparse.ArgumentParser(description="LocaLeShop-PS5 Local PKG Streaming Server")
    parser.add_argument("--host", default=os.environ.get("LOCALESHOP_HOST", "0.0.0.0"), help="Bind address (default: 0.0.0.0)")
    parser.add_argument("--port", type=int, default=int(os.environ.get("LOCALESHOP_PORT", "8095")), help="HTTP port (default: 8095)")
    parser.add_argument(
        "--dir",
        action="append",
        dest="dirs",
        help="Directory containing .pkg files (can be passed multiple times)",
    )
    parser.add_argument("--ps5", default=os.environ.get("LOCALESHOP_PS5_IP") or None, help="PS5 LAN IP address (e.g. 192.168.1.50)")
    parser.add_argument("--host-ip", default=os.environ.get("LOCALESHOP_HOST_IP") or None, help="Override advertised LAN IP")
    parser.add_argument("--config", default=str(DEFAULT_CONFIG_PATH), help="Path to config.json")
    args = parser.parse_args()

    dirs = args.dirs
    if not dirs and os.environ.get("LOCALESHOP_DIRS"):
        dirs = [d.strip() for d in os.environ["LOCALESHOP_DIRS"].split(",") if d.strip()]

    srv = create_server(
        host=args.host,
        port=args.port,
        directories=dirs,
        ps5_ip=args.ps5,
        config_path=Path(args.config),
    )
    if args.host_ip:
        srv.app_state.update_config({"host_ip_override": args.host_ip})
    cfg = srv.app_state.get_config()
    lan_ip = cfg.get("detected_lan_ip", "127.0.0.1")
    print("=" * 60)
    print("  LocaLeShop-PS5 Server Running")
    print(f"  Web eShop UI : http://{lan_ip}:{srv.server_port}/")
    print(f"  Catalog API  : http://{lan_ip}:{srv.server_port}/api/catalog")
    print(f"  PKG Folders  : {', '.join(cfg.get('directories', []))}")
    print(f"  Indexed PKGs : {len(srv.app_state.catalog)}")
    print("=" * 60)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        print("\nShutting down LocaLeShop-PS5...")
        srv.shutdown()


if __name__ == "__main__":
    main()
