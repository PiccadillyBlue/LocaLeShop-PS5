# LocaLeShop-PS5

A self-hosted local-network eShop & HTTP `.pkg` stream-installer for jailbroken **PlayStation 5** consoles.

Browse your local PS5 & PS4 `.pkg` library right from the PS5's **Media** tab (or any PC/phone browser) and stream-install packages directly over LAN into the PS5's native **Downloads/Uploads** background queue — no USB drives and no duplicating multi-gigabyte packages onto internal storage.

---

## Features

- **Zero-Dependency Server (`server/`)** — Pure Python 3 standard library (`ThreadingHTTPServer`). Runs on Linux, Windows, macOS, NAS boxes, Raspberry Pi, or Docker.
- **Direct On-Disk PKG Parsing** — Reads metadata & artwork directly from both **PS5 (`\x7fFIH` / `\x7fLIH` + `param.json`)** and **PS4 (`\x7fCNT` + `param.sfo`)** `.pkg` files without extracting them (`icon0.png` thumbnails, `pic0.png`/`pic1.png` hero banners, Title ID, Version, Region, Category).
- **HTTP/1.1 Range Streaming** — Full `HEAD`, `Accept-Ranges: bytes`, and `206 Partial Content` streaming with 1 MiB chunks and live transfer speed / progress telemetry.
- **Native PS5 Background Installs (`libSceAppInstUtil`)** — Standalone PS5 payload (`localeshop-daemon.elf`) calls `sceAppInstUtilInstallByPackage` on a background thread, handing downloads directly to PS5's native **Downloads/Uploads** queue so you can close the browser or play games while packages install.
- **Automatic PS5 Media-Tab Icon (`LCLS00001`)** — Pushing `localeshop-daemon.elf` automatically installs a **LocaLeShop** deeplink tile in your PS5's **Media** tab pointing directly to your server's 10-foot TV UI (`/?tv=1`).
- **Console-Friendly WebKit UI** — PlayStation 5 dark-glass card interface optimized for PS5 WebKit compatibility, DualSense controller navigation (`D-Pad` / `Left Stick`, `Cross`, `Circle`, `L1`/`R1` tabs, `Triangle` rescan), and automatic TV mode.
- **Flexible Backends** — Works with the included standalone `localeshop-daemon.elf` (port `12810`) or **etaHEN Direct Package Installer v2** (port `12800`).

---

## Architecture

```
PC / Linux Server / NAS (server/)          PlayStation 5 (ps5-payload/)
┌──────────────────────────────────┐       ┌──────────────────────────────────────┐
│  LocaLeShop-PS5 Server (Python)  │       │  localeshop-daemon.elf (port 12810)  │
│  • Parses PS5 FIH & PS4 CNT PKGs │ HTTP  │  • Installs Media-tab icon LCLS00001 │
│  • Serves eShop WebKit UI (:8095)│◄─────►│  • Calls libSceAppInstUtil directly  │
│  • HTTP/1.1 206 Range streaming  │  LAN  │    (sceAppInstUtilInstallByPackage)  │
│  • 1-click ELF push (:9021)      │       │  • Native PS5 toast notifications    │
└──────────────────────────────────┘       └──────────────────────────────────────┘
```

---

## Quick Start

### Option 1: Linux / NAS (`systemd` Service — Recommended)

```bash
git clone https://github.com/PiccadillyBlue/LocaLeShop-PS5.git
cd LocaLeShop-PS5

# Install as a boot-persistent systemd service (port 8095)
sudo ./deploy/install-service.sh

# Or as a user-level systemd service (no sudo)
./deploy/install-service.sh --user
```

Then open `http://<server-ip>:8095/` in your browser, click **Settings**, add your `.pkg` directory path(s) and PS5 IP address, and click **Save & Rescan**.

### Option 2: Docker Compose

```bash
# Edit docker-compose.yml to point /pkgs at your .pkg folder and set LOCALESHOP_PS5_IP
docker compose up -d
```

> Note: If you don't have compiled `.elf` files in `ps5-payload/build/` yet, build them first (see [Building the PS5 Payloads](#building-the-ps5-payloads)) or download them from Releases into `ps5-payload/build/`.

### Option 3: Windows / macOS

```powershell
python server/server.py --dir "/path/to/pkgs" --ps5 192.168.1.50 --port 8095
```

> **Windows Firewall:** Allow inbound TCP `8095` on your LAN network profile so the PS5 can connect back to your PC to stream `.pkg` files (otherwise the PS5 will return `0x80431068` / `SCE_HTTP_ERROR_TIMEOUT`):
> ```powershell
> New-NetFirewallRule -DisplayName "LocaLeShop-PS5 (TCP 8095)" -Direction Inbound -Protocol TCP -LocalPort 8095 -Profile Private,Public -Action Allow
> ```

---

## PS5 Setup & Media-Tab Icon

1. Make sure `ps5-payload-elfldr` is running on your PS5 (default TCP port `9021`).
2. Place `localeshop-daemon.elf` (and optionally `localeshop-browser.elf`) in `ps5-payload/build/` — either from GitHub Releases or built from source below.
3. Open the LocaLeShop Web UI (`http://<server-ip>:8095/`), configure your **PS5 IP Address** in **Settings**, and click **Push Payload**.
4. The server automatically:
   - Sends `localeshop-daemon.elf` to your PS5 (`:9021`).
   - Saves your server's LAN URL into `/data/localeshop.cfg` on the PS5.
   - Registers the **LocaLeShop** deeplink icon (`LCLS00001`) in your PS5's **Media** tab pointing to `http://<server-ip>:8095/?tv=1`.
5. Open **LocaLeShop** from your PS5's **Media** tab anytime, select any title, and press **Queue Background Install on PS5**!

---

## Building the PS5 Payloads

The PS5 payloads are **generic by default** — they read the server URL automatically from `/data/localeshop.cfg` (populated when you click **Push Payload**), so one build works on any LAN.

### With Docker (Zero Local SDK Setup)
```bash
cd ps5-payload
docker build -t localeshop-ps5-builder .
docker run --rm -v "$(pwd):/src" localeshop-ps5-builder
```

### With Local [`ps5-payload-dev/sdk`](https://github.com/ps5-payload-dev/sdk)
```bash
export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk
make -C ps5-payload

# Optional: bake a fallback default server URL into the ELF
make -C ps5-payload LOCALESHOP_URL=http://192.168.1.100:8095/
```

Outputs in `ps5-payload/build/`:
- `localeshop-daemon.elf` — Background HTTP/JSON installer daemon (`:12810`) + Media-tab tile installer.
- `localeshop-browser.elf` — One-shot console launcher (opens the PS5 Web Browser to LocaLeShop and starts the daemon if not already running).
- `localeshop-client.elf` — Minimal CLI/optional SDL2 catalog client.

---

## Environment Variables & CLI Flags

| CLI Flag | Environment Variable | Default | Description |
|---|---|---|---|
| `--host` | `LOCALESHOP_HOST` | `0.0.0.0` | Interface to bind |
| `--port` | `LOCALESHOP_PORT` | `8095` | HTTP listen port |
| `--dir` | `LOCALESHOP_DIRS` | `./pkgs` | Comma-separated (env) or repeatable (CLI) `.pkg` directories |
| `--ps5` | `LOCALESHOP_PS5_IP` | *(empty)* | PS5 LAN IP address |
| `--host-ip` | `LOCALESHOP_HOST_IP` | *(auto)* | Override advertised LAN IP sent to PS5 |
| `--config` | `LOCALESHOP_CONFIG` | `server/config.json` | Path to persistent JSON config |

---

## Running Tests

```bash
python3 tests/test_server.py
```

The test suite generates synthetic PS4 (`\x7fCNT` + `PARAM.SFO` + `icon0.png`) and PS5 (`param.json`) packages, spins up the server + a mock PS5 daemon, and verifies binary parsing, catalog/icon APIs, HTTP `HEAD`/`206`/`416` Range streaming, and PS5 install/open-UI endpoints.

---

## Disclaimer

LocaLeShop-PS5 is a local network utility intended for installing your own backups and homebrew `.pkg` files on consoles you own. No copyrighted content or keys are included.

## License

[GPL-3.0](LICENSE)
