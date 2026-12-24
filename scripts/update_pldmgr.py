#!/usr/bin/env python3
"""
Generate or update `pldmgr/payloads.json` for PS5 Payload Manager (`itsPLK/ps5-payload-manager`).

Computes SHA-256 checksums from compiled ELFs in `ps5-payload/build/` and writes
an Object Wrapper manifest pointing to GitHub Releases `latest/download/` URLs
so `pldmgr` automatically detects and installs new releases.
"""

from __future__ import annotations

import argparse
import datetime
import hashlib
import json
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_BUILD_DIR = ROOT / "ps5-payload" / "build"
DEFAULT_OUT = ROOT / "pldmgr" / "payloads.json"
DEFAULT_REPO = "PiccadillyBlue/LocaLeShop-PS5"


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(65536)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def build_manifest(
    version: str,
    build_dir: Path,
    repo: str,
    release_tag: str = "",
    date_str: str = "",
) -> dict:
    if not date_str:
        date_str = datetime.date.today().isoformat()

    if release_tag:
        base_dl = f"https://github.com/{repo}/releases/download/{release_tag}"
    else:
        base_dl = f"https://github.com/{repo}/releases/latest/download"

    entries = [
        {
            "id": "localeshop-daemon",
            "name": "LocaLeShop-PS5 (All-in-One)",
            "filename": "localeshop-daemon.elf",
            "url": f"{base_dl}/localeshop-daemon.elf",
            "description": (
                "All-in-one PS5 eShop & PKG stream-installer on port 12810. "
                "Browse and stream-install PS5/PS4 PKGs directly from SMB2/3 shares, "
                "USB/local storage, or optional LAN servers into PS5 Downloads/Uploads."
            ),
            "version": version,
            "last_update": date_str,
            "category": "Networking & Servers",
            "author": "PiccadillyBlue",
            "icon_key": "localeshop",
        },
        {
            "id": "localeshop-browser",
            "name": "LocaLeShop-PS5 Launcher",
            "filename": "localeshop-browser.elf",
            "url": f"{base_dl}/localeshop-browser.elf",
            "description": (
                "One-click launcher that starts the all-in-one LocaLeShop daemon "
                "if not already running and opens the PS5 Web Browser to the 10-foot TV eShop UI."
            ),
            "version": version,
            "last_update": date_str,
            "category": "Utilities & Tools",
            "author": "PiccadillyBlue",
            "icon_key": "localeshop",
        },
    ]

    for item in entries:
        elf = build_dir / item["filename"]
        if elf.is_file():
            item["checksum"] = sha256_file(elf)

    return {
        "name": "LocaLeShop-PS5",
        "icons_url": "icons.json",
        "payloads": entries,
    }


def main() -> None:
    parser = argparse.ArgumentParser(description="Update pldmgr/payloads.json manifest")
    parser.add_argument("--version", required=True, help="Release version string (e.g. v2.0.0)")
    parser.add_argument("--tag", default="", help="Optional specific GitHub release tag (default: latest)")
    parser.add_argument("--repo", default=DEFAULT_REPO, help="GitHub owner/repo")
    parser.add_argument("--build-dir", default=str(DEFAULT_BUILD_DIR), help="Directory containing built .elf files")
    parser.add_argument("--out", default=str(DEFAULT_OUT), help="Output JSON path")
    args = parser.parse_args()

    manifest = build_manifest(
        version=args.version,
        build_dir=Path(args.build_dir),
        repo=args.repo,
        release_tag=args.tag,
    )
    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print(f"Wrote {out_path} ({len(manifest['payloads'])} payloads, version={args.version})")


if __name__ == "__main__":
    main()
