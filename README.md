# LocaLeShop-PS5

An **all-in-one standalone eShop & `.pkg` stream-installer** for jailbroken **PlayStation 5** consoles — browse and stream-install PS5 & PS4 `.pkg` files directly from **SMB2/SMB3 network shares**, **USB drives / local storage**, or an **optional LocaLeShop LAN server** straight into the PS5's native **Downloads/Uploads** background queue.

No PC software required. No USB copying. No duplicating multi-gigabyte packages onto internal storage.

---

## Features

- **All-in-One Standalone PS5 Payload (`localeshop-daemon.elf`)** — Self-contained 613 KB PS5 binary with an embedded WebKit eShop UI, native C PKG parser, `libsmb2` SMB2/SMB3 client (with NTLMv2 + SMB3 signing/encryption), and a multi-threaded HTTP/1.1 `206 Partial Content` Range-streaming bridge on port `12810`.
- **Direct SMB2/SMB3 Streaming (Zero Host Software)** — Point LocaLeShop at any Windows share, Samba NAS, TrueNAS, Synology, macOS share, or router USB share. Packages stream straight from SMB → RAM buffer → loopback HTTP → PS5 `libSceAppInstUtil` (`sceAppInstUtilInstallByPackage`).
- **USB & Local PS5 Folders Included** — Automatically indexes `/mnt/usb0`, `/mnt/usb1`, and `/data/pkg` alongside your SMB shares.
- **Instant Re-Opens via On-Disk Cache** — Caches parsed PKG metadata and `icon0.png` artwork under `/data/localeshop/cache/` (invalidated by file size & mtime) so large SMB libraries load instantaneously.
- **Optional LAN Server Auto-Discovery (UDP `12811`)** — If you also run the optional zero-dependency Python server (`server/server.py`) on a PC/NAS (for Rest-Mode download persistence or non-SMB setups), the PS5 payload can auto-discover it on the LAN and aggregate its catalog directly into the PS5 UI — streaming those packages straight from the remote server's HTTP URL.
- **Direct On-Disk / Over-SMB PKG Parsing** — Reads metadata & artwork directly from both **PS5 (`\x7fFIH` / `\x7fLIH` + `param.json`)** and **PS4 (`\x7fCNT` + `param.sfo`)** `.pkg` files without extracting or downloading the full file (`icon0.png` thumbnails, `pic0.png`/`pic1.png` hero banners, Title ID, Version, Region, Category).
- **Automatic PS5 Media-Tab Icon (`LCLS00001`)** — Launching `localeshop-daemon.elf` or `localeshop-browser.elf` automatically registers a **LocaLeShop** deeplink tile in your PS5's **Media** tab pointing directly to `http://127.0.0.1:12810/?tv=1`.
- **Manage from Phone, PC, or DualSense** — Open `http://<ps5-ip>:12810/` from any phone/PC browser to type SMB share paths & credentials comfortably, or browse right on your TV with DualSense navigation (`D-Pad` / `Left Stick`, `Cross`, `Circle`, `L1`/`R1` tabs, `Triangle` rescan).

---

## Architecture

### Primary Mode: All-in-One Standalone PS5 Payload (No Server Needed)
```
Windows / Samba / NAS (SMB2/3)      PlayStation 5 (localeshop-daemon.elf :12810)
┌─────────────────────────────┐     ┌────────────────────────────────────────────┐
│ Plain shared folder         │SMB2 │ • libsmb2 client (browse + pread)          │
│ with .pkg files             │◄───►│ • C PKG parser + /data/localeshop/cache    │
│ (zero software installed)   │     │ • Embedded WebKit UI (:12810 & Media tile) │
└─────────────────────────────┘     │ • Multi-threaded HTTP 206 Range bridge     │
                                    └─────────────────────▲──────────────────────┘
Optional LAN Server (:8095)                               │ http://127.0.0.1:12810/pkg/...
┌─────────────────────────────┐                           ▼
│ server/server.py (optional) │───UDP 12811 discover──► PS5 Native Downloads/Uploads
│ Direct HTTP streaming       │   (Rest-Mode safe)      (libSceAppInstUtil)
└─────────────────────────────┘
```

---

## Quick Start

### Standalone PS5 Mode (Recommended — Zero PC Software)

1. Push `ps5-payload/build/localeshop-daemon.elf` (or `localeshop-browser.elf` to immediately open the UI) to your PS5's `elfldr` on TCP port `9021`:
   ```bash
   nc -q 1 <ps5-ip> 9021 < ps5-payload/build/localeshop-daemon.elf
   ```
2. A PS5 toast displays your console URL (`http://<ps5-ip>:12810/`) and adds the **LocaLeShop** icon (`LCLS00001`) to your PS5's **Media** tab.
3. Open **LocaLeShop** on your PS5 Media tab — or open `http://<ps5-ip>:12810/` on your phone/PC — click **Settings**, add your SMB share(s) (click **Test Share** to verify), or click **Scan LAN Now** to link an optional LocaLeShop server, then click **Save & Rescan**.
4. Pick any title and press **Queue Background Install on PS5**!

### Automatic Updates via `pldmgr` (PS5 Payload Manager)

Add this custom repository URL in **PS5 Payload Manager** (`Settings` → `Manage Sources` → `+ Add Source`):

```
https://raw.githubusercontent.com/PiccadillyBlue/LocaLeShop-PS5/main/pldmgr/payloads.json
```

`pldmgr` will automatically track new releases of `localeshop-daemon.elf`, verify its SHA-256 checksum, and let you update with one click.

Each GitHub Release ships just two files:
- **`localeshop-daemon.elf`** — All-in-one standalone PS5 payload (SMB + USB/Local + embedded UI + LAN discovery).
- **`localeshop-server-<version>.zip`** — Optional zero-dependency Python PC/NAS server bundle.

---

### Optional PC / NAS Server Mode (`server/`)

Running the optional Python server is useful if you want downloads to continue across PS5 Rest Mode or prefer serving local folders over HTTP instead of SMB. It automatically responds to UDP port `12811` discovery beacons from the PS5 payload.

#### Linux / NAS (`systemd` Service)
```bash
git clone https://github.com/PiccadillyBlue/LocaLeShop-PS5.git
cd LocaLeShop-PS5

# Install as a boot-persistent systemd service (port 8095)
sudo ./deploy/install-service.sh

# Or as a user-level systemd service (no sudo)
./deploy/install-service.sh --user
```

#### Docker Compose
```bash
# Edit docker-compose.yml to point /pkgs at your .pkg folder and set LOCALESHOP_PS5_IP
docker compose up -d
```

#### Windows / macOS
```powershell
python server/server.py --dir "/path/to/pkgs" --ps5 192.168.1.50 --port 8095
```

> **Windows Firewall:** Allow inbound TCP `8095` (HTTP streaming) and UDP `12811` (optional LAN discovery) on your LAN profile:
> ```powershell
> New-NetFirewallRule -DisplayName "LocaLeShop-PS5 (TCP 8095)" -Direction Inbound -Protocol TCP -LocalPort 8095 -Profile Private,Public -Action Allow
> New-NetFirewallRule -DisplayName "LocaLeShop-PS5 Discovery (UDP 12811)" -Direction Inbound -Protocol UDP -LocalPort 12811 -Profile Private,Public -Action Allow
> ```

---

## Building the PS5 Payloads

`libsmb2` is vendored in `ps5-payload/third_party/libsmb2/` and compiled directly into a static archive with zero external dependencies.

### With Docker (Zero Local SDK Setup)
```bash
cd ps5-payload
docker build -t localeshop-ps5-builder .
docker run --rm -v "$(pwd)/..:/repo" -w /repo/ps5-payload localeshop-ps5-builder
```

### With Local [`ps5-payload-dev/sdk`](https://github.com/ps5-payload-dev/sdk)
```bash
export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk
make -C ps5-payload -j
```

Outputs in `ps5-payload/build/`:
- `localeshop-daemon.elf` — All-in-one standalone PS5 eShop, multi-threaded SMB→HTTP Range bridge (`:12810`), LAN server discovery, installed-title detection, `libSceAppInstUtil` installer, and Media-tab tile registrar.

---

## Running Tests

### Python Server & UDP Discovery Tests
```bash
python3 tests/test_server.py
```

### Native C Core Tests (PKG Parser, Config Persistence, Metadata/Icon Cache)
```bash
make -C ps5-payload test-host
```

---

## Disclaimer

LocaLeShop-PS5 is a local network utility intended for installing your own backups and homebrew `.pkg` files on consoles you own. No copyrighted content or keys are included.

## License

[GPL-3.0](LICENSE) (includes vendored [`libsmb2`](ps5-payload/third_party/libsmb2/LICENCE-LGPL-2.1.txt) under LGPL-2.1)
