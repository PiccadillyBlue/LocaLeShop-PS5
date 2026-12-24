"""
LocaLeShop-PS5 — PS5 Network Bridge Client.

Supports:
  1. Standalone LocaLeShop PS5 Payload Daemon (`localeshop-daemon.elf`, port 12810)
     which calls `libSceAppInstUtil` (`sceAppInstUtilInstallByPackage`) directly.
  2. etaHEN Direct Package Installer (DPI v2, port 12800) as an optional fallback.
  3. PS5 ELF Loader (`elfldr`, port 9021) for one-click payload deployment over LAN.
"""

from __future__ import annotations

import json
import os
import socket
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path
from typing import Any, Dict, Optional


class PS5ClientError(RuntimeError):
    """Raised when communication with the PS5 fails."""


def detect_lan_ip(target_ip: str = "") -> str:
    """Best-effort detection of the local LAN IPv4 address reachable by the PS5."""
    probe_host = target_ip.strip() if target_ip and target_ip.strip() else "8.8.8.8"
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.connect((probe_host, 80))
        ip = sock.getsockname()[0]
        if ip and not ip.startswith("127."):
            return ip
    except OSError:
        pass
    finally:
        sock.close()

    try:
        hostname_ip = socket.gethostbyname(socket.gethostname())
        if hostname_ip and not hostname_ip.startswith("127."):
            return hostname_ip
    except OSError:
        pass
    return "127.0.0.1"


def _http_json(
    url: str,
    method: str = "GET",
    payload: Optional[Dict[str, Any]] = None,
    timeout: float = 5.0,
) -> Dict[str, Any]:
    """
    Send a single-buffer HTTP/1.1 JSON request so embedded/PS5 daemons receive
    headers + body together without TCP split-packet issues.
    """
    parsed = urllib.parse.urlparse(url)
    host = parsed.hostname or "127.0.0.1"
    port = parsed.port or 80
    path = parsed.path or "/"
    if parsed.query:
        path = f"{path}?{parsed.query}"

    body_bytes = json.dumps(payload).encode("utf-8") if payload is not None else b""
    req_lines = [
        f"{method} {path} HTTP/1.1",
        f"Host: {host}:{port}",
        "Accept: application/json",
        "Connection: close",
    ]
    if payload is not None:
        req_lines.append("Content-Type: application/json")
        req_lines.append(f"Content-Length: {len(body_bytes)}")
    raw_request = ("\r\n".join(req_lines) + "\r\n\r\n").encode("ascii") + body_bytes

    try:
        with socket.create_connection((host, port), timeout=timeout) as sock:
            sock.settimeout(timeout)
            sock.sendall(raw_request)
            chunks = []
            while True:
                try:
                    chunk = sock.recv(65536)
                except OSError:
                    if chunks:
                        break
                    raise
                if not chunk:
                    break
                chunks.append(chunk)
    except OSError as exc:
        raise PS5ClientError(f"Network error contacting PS5 at {host}:{port}: {exc}") from exc

    raw_resp = b"".join(chunks)
    if b"\r\n\r\n" not in raw_resp:
        raise PS5ClientError(f"Invalid HTTP response from PS5 at {url}")

    header_blob, resp_body = raw_resp.split(b"\r\n\r\n", 1)
    status_line = header_blob.split(b"\r\n", 1)[0].decode("ascii", errors="replace")
    parts = status_line.split(" ", 2)
    status_code = int(parts[1]) if len(parts) >= 2 and parts[1].isdigit() else 500
    reason = parts[2] if len(parts) >= 3 else ""

    text = resp_body.decode("utf-8", errors="replace").strip()
    if status_code >= 400:
        raise PS5ClientError(f"PS5 returned HTTP {status_code}: {text or reason}")

    if not text:
        return {"ok": True, "status_code": status_code}
    try:
        obj = json.loads(text)
        if isinstance(obj, dict):
            obj.setdefault("ok", 200 <= status_code < 300)
            obj.setdefault("status_code", status_code)
            return obj
        return {"ok": True, "data": obj, "status_code": status_code}
    except ValueError:
        return {"ok": 200 <= status_code < 300, "raw": text, "status_code": status_code}


def check_ps5_status(
    ps5_ip: str,
    daemon_port: int = 12810,
    backend: str = "localeshop-daemon",
    dpi_port: int = 12800,
    timeout: float = 2.5,
) -> Dict[str, Any]:
    """Ping the configured PS5 installer backend and return connectivity/status."""
    if not ps5_ip or not ps5_ip.strip():
        return {
            "online": False,
            "configured": False,
            "backend": backend,
            "message": "PS5 IP address not configured",
        }

    ip = ps5_ip.strip()
    if backend == "etahen-dpi":
        # Probe TCP connectivity on DPI v2 port
        try:
            with socket.create_connection((ip, int(dpi_port)), timeout=timeout):
                return {
                    "online": True,
                    "configured": True,
                    "backend": "etahen-dpi",
                    "endpoint": f"http://{ip}:{dpi_port}",
                    "message": "etaHEN DPI v2 reachable",
                }
        except OSError as exc:
            return {
                "online": False,
                "configured": True,
                "backend": "etahen-dpi",
                "endpoint": f"http://{ip}:{dpi_port}",
                "message": f"etaHEN DPI v2 unreachable: {exc}",
            }

    # Default: Standalone LocaLeShop PS5 payload daemon
    health_url = f"http://{ip}:{int(daemon_port)}/health"
    try:
        info = _http_json(health_url, method="GET", timeout=timeout)
        task_status: Dict[str, Any] = {}
        try:
            task_status = _http_json(f"http://{ip}:{int(daemon_port)}/status", method="GET", timeout=timeout)
        except PS5ClientError:
            pass
        return {
            "online": True,
            "configured": True,
            "backend": "localeshop-daemon",
            "endpoint": f"http://{ip}:{daemon_port}",
            "daemon_info": info,
            "task_status": task_status,
            "message": "LocaLeShop PS5 daemon connected",
        }
    except PS5ClientError as exc:
        return {
            "online": False,
            "configured": True,
            "backend": "localeshop-daemon",
            "endpoint": f"http://{ip}:{daemon_port}",
            "message": str(exc),
        }


def trigger_pkg_install(
    ps5_ip: str,
    pkg_url: str,
    title: str = "",
    content_id: str = "",
    icon_url: str = "",
    daemon_port: int = 12810,
    backend: str = "localeshop-daemon",
    dpi_port: int = 12800,
    timeout: float = 10.0,
) -> Dict[str, Any]:
    """Send a stream-install command for `pkg_url` to the PS5."""
    if not ps5_ip or not ps5_ip.strip():
        raise PS5ClientError("PS5 IP address is not configured. Set it in Settings first.")

    ip = ps5_ip.strip()

    if backend == "etahen-dpi":
        # etaHEN Direct Package Installer v2 HTTP endpoint
        # Accepts POST /url or query-based direct install URL
        endpoint = f"http://{ip}:{int(dpi_port)}/url"
        form_data = urllib.parse.urlencode({"url": pkg_url}).encode("utf-8")
        req = urllib.request.Request(
            endpoint,
            data=form_data,
            headers={"Content-Type": "application/x-www-form-urlencoded"},
            method="POST",
        )
        try:
            with urllib.request.urlopen(req, timeout=timeout) as resp:
                body = resp.read().decode("utf-8", errors="replace").strip()
                return {
                    "ok": 200 <= resp.status < 300,
                    "backend": "etahen-dpi",
                    "pkg_url": pkg_url,
                    "response": body or "Install queued via etaHEN DPI v2",
                }
        except urllib.error.URLError as exc:
            raise PS5ClientError(f"etaHEN DPI v2 request failed: {exc}") from exc

    # Standalone LocaLeShop PS5 Payload Daemon (libSceAppInstUtil)
    endpoint = f"http://{ip}:{int(daemon_port)}/install"
    payload = {
        "url": pkg_url,
        "title": title,
        "content_id": content_id,
        "icon_url": icon_url,
    }
    resp = _http_json(endpoint, method="POST", payload=payload, timeout=timeout)
    resp.setdefault("backend", "localeshop-daemon")
    resp.setdefault("pkg_url", pkg_url)
    return resp


def push_elf_payload(
    ps5_ip: str,
    elf_path: str,
    elfldr_port: int = 9021,
    daemon_port: int = 12810,
    timeout: float = 10.0,
) -> Dict[str, Any]:
    """Push a compiled PS5 `.elf` payload to `ps5-payload-elfldr` (default TCP 9021)."""
    if not ps5_ip or not ps5_ip.strip():
        raise PS5ClientError("PS5 IP address is not configured.")

    path = Path(elf_path)
    if not path.exists() or not path.is_file():
        raise PS5ClientError(
            f"Payload ELF not found at '{path}'. Build `ps5-payload/` first with `make` or Docker."
        )

    data = path.read_bytes()
    if len(data) < 4 or data[:4] != b"\x7fELF":
        raise PS5ClientError(f"File '{path.name}' is not a valid ELF binary.")

    # Gracefully ask any running v1.1+ daemon to exit when replacing the daemon itself
    if int(daemon_port) > 0:
        try:
            _http_json(f"http://{ps5_ip.strip()}:{int(daemon_port)}/shutdown", method="POST", payload={}, timeout=1.5)
        except PS5ClientError:
            pass

    try:
        with socket.create_connection((ps5_ip.strip(), int(elfldr_port)), timeout=timeout) as sock:
            sock.sendall(data)
            sock.shutdown(socket.SHUT_WR)
    except OSError as exc:
        raise PS5ClientError(
            f"Failed to send payload to {ps5_ip}:{elfldr_port}: {exc}"
        ) from exc

    return {
        "ok": True,
        "elf": path.name,
        "bytes_sent": len(data),
        "target": f"{ps5_ip.strip()}:{elfldr_port}",
    }


def open_ui_on_ps5(
    ps5_ip: str,
    ui_url: str,
    daemon_port: int = 12810,
    browser_elf_path: str = "",
    elfldr_port: int = 9021,
    timeout: float = 8.0,
) -> Dict[str, Any]:
    """
    Launch the LocaLeShop Web UI in the PS5's built-in Web Browser.

    1. Tries `POST /open-ui` on the running `localeshop-daemon.elf` (v1.2+).
    2. Falls back to pushing `localeshop-browser.elf` via `elfldr` (port 9021).
    """
    if not ps5_ip or not ps5_ip.strip():
        raise PS5ClientError("PS5 IP address is not configured. Set it in Settings first.")

    ip = ps5_ip.strip()
    try:
        resp = _http_json(
            f"http://{ip}:{int(daemon_port)}/open-ui",
            method="POST",
            payload={"url": ui_url},
            timeout=timeout,
        )
        resp.setdefault("method", "daemon")
        resp.setdefault("url", ui_url)
        return resp
    except PS5ClientError as daemon_err:
        if browser_elf_path and Path(browser_elf_path).is_file():
            data = Path(browser_elf_path).read_bytes()
            try:
                with socket.create_connection((ip, int(elfldr_port)), timeout=timeout) as sock:
                    sock.sendall(data)
                    sock.shutdown(socket.SHUT_WR)
                return {
                    "ok": True,
                    "method": "elfldr",
                    "elf": Path(browser_elf_path).name,
                    "url": ui_url,
                    "message": "Launched localeshop-browser.elf via elfldr",
                }
            except OSError as elf_err:
                raise PS5ClientError(
                    f"Daemon /open-ui failed ({daemon_err}) and elfldr fallback failed ({elf_err})"
                ) from elf_err
        raise daemon_err


def fetch_installed_title_ids(
    ps5_ip: str,
    title_ids: list[str],
    daemon_port: int = 12810,
    timeout: float = 2.0,
) -> Optional[set[str]]:
    """
    Query the PS5 LocaLeShop daemon (`POST /installed`) to see which Title IDs
    from `title_ids` are currently installed on the console.
    Returns a set of installed Title IDs (uppercase), or None if unreachable.
    """
    if not ps5_ip or not ps5_ip.strip():
        return None
    unique_ids = sorted({t.strip() for t in title_ids if t and t.strip()})
    if not unique_ids:
        return set()
    try:
        resp = _http_json(
            f"http://{ps5_ip.strip()}:{int(daemon_port)}/installed",
            method="POST",
            payload={"title_ids": unique_ids},
            timeout=timeout,
        )
        installed = resp.get("installed")
        if isinstance(installed, list):
            return {str(t).upper() for t in installed if t}
    except PS5ClientError:
        pass
    return None


def install_media_tile_on_ps5(
    ps5_ip: str,
    server_url: str,
    daemon_port: int = 12810,
    wait_seconds: float = 6.0,
    timeout: float = 15.0,
) -> Dict[str, Any]:
    """
    Ask the running LocaLeShop PS5 daemon (v1.3+) to save `server_url` into
    `/data/localeshop.cfg` and install/update the LocaLeShop Media-tab icon (LCLS00001).
    """
    if not ps5_ip or not ps5_ip.strip():
        raise PS5ClientError("PS5 IP address is not configured.")

    ip = ps5_ip.strip()
    port = int(daemon_port)
    deadline = time.time() + max(0.0, wait_seconds)
    while time.time() < deadline:
        try:
            with socket.create_connection((ip, port), timeout=1.0):
                break
        except OSError:
            time.sleep(0.35)

    return _http_json(
        f"http://{ip}:{port}/install-tile",
        method="POST",
        payload={"url": server_url},
        timeout=timeout,
    )
