"""
LocaLeShop-PS5 — Pure-Python PS4/PS5 PKG Header & Metadata Parser.

Parses PlayStation `.pkg` (`\x7fCNT` magic) archives directly from disk without
extracting the package:
  - PKG header fields (content_id, content_type, flags, entry table, size)
  - `param.sfo` (entry ID 0x1000) for PS4/FPKG titles
  - `param.json` (entry ID 0x1260 / 0x1240 / 0x1200 fallback scan) for PS5 PKGs
  - `icon0.png` (entry ID 0x1200) and `pic1.png` (entry ID 0x1202) artwork
"""

from __future__ import annotations

import hashlib
import json
import os
import struct
from dataclasses import asdict, dataclass, field
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

PKG_MAGIC = b"\x7fCNT"
FIH_MAGIC = b"\x7fFIH"
LIH_MAGIC = b"\x7fLIH"
SFO_MAGIC = b"\x00PSF"

# Standard PlayStation PKG entry IDs
ENTRY_ID_PARAM_SFO = 0x00001000
ENTRY_ID_PLAYGO_CHUNK_DAT = 0x00001001
ENTRY_ID_ICON0_PNG = 0x00001200
ENTRY_ID_PIC0_PNG = 0x00001201
ENTRY_ID_PIC1_PNG = 0x00001202
ENTRY_ID_PS5_PIC0_PNG = 0x00001220  # PS5 hero banner PNG
ENTRY_ID_PARAM_JSON_ALT = 0x00001260
ENTRY_ID_PARAM_JSON = 0x00002000  # Standard PS5 param.json entry id

# SFO category -> friendly type mapping
CATEGORY_LABELS: Dict[str, str] = {
    "gd": "Game",
    "gp": "Update",
    "ac": "DLC",
    "gde": "Game",
    "gdc": "Game",
    "gda": "Homebrew",
    "gdb": "Homebrew",
    "gdd": "Demo",
    "gdo": "App",
    "app": "App",
    "ps5_game": "PS5 Game",
    "ps5_app": "PS5 App",
}

# Content-ID prefix -> region mapping
REGION_MAP: Dict[str, str] = {
    "UP": "USA",
    "EP": "EUR",
    "JP": "JPN",
    "HP": "ASIA",
    "KP": "KOR",
    "IP": "INTL",
    "IV": "HB",
}


@dataclass
class PkgEntry:
    entry_id: int
    filename_offset: int
    flags1: int
    flags2: int
    offset: int
    size: int


@dataclass
class PkgMetadata:
    id: str
    filename: str
    filepath: str
    size_bytes: int
    mtime: float
    title: str
    title_id: str = ""
    content_id: str = ""
    version: str = ""
    app_version: str = ""
    system_version: str = ""
    category: str = "Game"
    category_code: str = ""
    platform: str = "PS4/PS5"
    region: str = ""
    has_icon: bool = False
    has_banner: bool = False
    icon_offset: int = 0
    icon_size: int = 0
    banner_offset: int = 0
    banner_size: int = 0
    extra: Dict[str, Any] = field(default_factory=dict)

    def to_public_dict(self) -> Dict[str, Any]:
        """Return JSON-serializable catalog item (without internal file offsets)."""
        return {
            "id": self.id,
            "filename": self.filename,
            "size_bytes": self.size_bytes,
            "size_human": format_bytes(self.size_bytes),
            "mtime": self.mtime,
            "title": self.title,
            "title_id": self.title_id,
            "content_id": self.content_id,
            "version": self.app_version or self.version,
            "app_version": self.app_version,
            "system_version": self.system_version,
            "category": self.category,
            "category_code": self.category_code,
            "platform": self.platform,
            "region": self.region,
            "has_icon": self.has_icon,
            "has_banner": self.has_banner,
            "icon_url": f"/api/icon/{self.id}" if self.has_icon else "",
            "banner_url": f"/api/banner/{self.id}" if self.has_banner else "",
            "download_path": f"/pkg/{self.id}/{self.filename}",
        }


def format_bytes(num: int) -> str:
    value = float(num)
    for unit in ("B", "KB", "MB", "GB", "TB"):
        if value < 1024.0 or unit == "TB":
            return f"{value:.2f} {unit}" if unit != "B" else f"{int(value)} B"
        value /= 1024.0
    return f"{num} B"


def _make_pkg_id(filepath: str) -> str:
    """Stable short ID derived from normalized absolute path."""
    norm = os.path.normcase(os.path.abspath(filepath))
    return hashlib.sha256(norm.encode("utf-8")).hexdigest()[:16]


def _format_sys_ver(raw: Any) -> str:
    if isinstance(raw, str):
        s = raw.strip()
        if s.lower().startswith("0x"):
            try:
                raw = int(s, 16)
            except ValueError:
                return s
        else:
            return s
    if isinstance(raw, int) and raw > 0:
        # PS4/PS5 BCD system version e.g. 0x09000000 -> 9.00
        major = (raw >> 24) & 0xFF
        minor = (raw >> 16) & 0xFF
        return f"{major:x}.{minor:02x}"
    return ""


def parse_param_sfo(data: bytes) -> Dict[str, Any]:
    """Parse a Sony PlayStation PARAM.SFO binary blob into a dict."""
    if len(data) < 20 or data[:4] != SFO_MAGIC:
        return {}

    _version, key_table_offset, data_table_offset, entry_count = struct.unpack_from(
        "<IIII", data, 4
    )
    result: Dict[str, Any] = {}

    for i in range(entry_count):
        base = 20 + i * 16
        if base + 16 > len(data):
            break
        key_offset, data_fmt, data_len, _data_max_len, data_offset = struct.unpack_from(
            "<HHIII", data, base
        )
        key_start = key_table_offset + key_offset
        key_end = data.find(b"\x00", key_start)
        if key_end == -1:
            continue
        key = data[key_start:key_end].decode("utf-8", errors="replace")

        val_start = data_table_offset + data_offset
        val_end = val_start + data_len
        if val_end > len(data):
            continue
        raw_val = data[val_start:val_end]

        if data_fmt in (0x0004, 0x0204):  # UTF-8 string
            result[key] = raw_val.rstrip(b"\x00").decode("utf-8", errors="replace")
        elif data_fmt == 0x0404 and len(raw_val) >= 4:  # uint32
            result[key] = struct.unpack_from("<I", raw_val, 0)[0]
        else:
            result[key] = raw_val.hex()

    return result


def parse_param_json(data: bytes) -> Dict[str, Any]:
    """Parse a PS5 param.json blob into normalized metadata fields."""
    try:
        obj = json.loads(data.decode("utf-8", errors="replace"))
    except (ValueError, UnicodeDecodeError):
        return {}
    if not isinstance(obj, dict):
        return {}
    return obj


def _read_pkg_entries(f, file_size: int) -> Tuple[str, int, List[PkgEntry], bool]:
    """
    Read the `\x7fCNT` PKG header and entry table.

    Supports both:
      - Standard PS4 / FPKG (`\x7fCNT` at offset 0)
      - Native PS5 FIH / LIH packages (`\x7fFIH` or `\x7fLIH` at offset 0, with the
        embedded `\x7fCNT` container at the uint64 LE offset stored at header+0x58).

    Returns (content_id, pkg_content_type, entries, is_ps5_container).
    """
    f.seek(0)
    lead = f.read(0x100)
    if len(lead) < 0x80:
        raise ValueError("File too small to be a PlayStation PKG")

    cnt_base = 0
    is_ps5_container = False

    if lead[:4] == PKG_MAGIC:
        header = lead
    elif lead[:4] in (FIH_MAGIC, LIH_MAGIC):
        is_ps5_container = True
        cnt_base = struct.unpack_from("<Q", lead, 0x58)[0]
        if cnt_base == 0 or cnt_base + 0x100 > file_size:
            raise ValueError(f"PS5 FIH/LIH container has invalid CNT offset: {hex(cnt_base)}")
        f.seek(cnt_base)
        header = f.read(0x100)
        if len(header) < 0x80 or header[:4] != PKG_MAGIC:
            raise ValueError(f"Expected \\x7fCNT at FIH offset {hex(cnt_base)}")
    else:
        raise ValueError("Not a valid PlayStation PKG file (missing \\x7fCNT or \\x7fFIH magic)")

    # Big-endian PKG header fields (PS4 / PS5 CNT format)
    # 0x10: pkg_entry_count (uint32 BE)
    # 0x18: pkg_table_offset (uint32 BE)
    # 0x40: pkg_content_id (36 bytes ASCII)
    # 0x74: pkg_content_type (uint32 BE)
    entry_count = struct.unpack_from(">I", header, 0x10)[0]
    table_offset = struct.unpack_from(">I", header, 0x18)[0]
    content_id = (
        header[0x40:0x64].split(b"\x00", 1)[0].decode("ascii", errors="replace").strip()
    )
    content_type = struct.unpack_from(">I", header, 0x74)[0]

    entries: List[PkgEntry] = []
    abs_table_offset = cnt_base + table_offset
    if 0 < entry_count <= 4096 and abs_table_offset + entry_count * 32 <= file_size:
        f.seek(abs_table_offset)
        table_bytes = f.read(entry_count * 32)
        for i in range(entry_count):
            off = i * 32
            if off + 32 > len(table_bytes):
                break
            eid, fn_off, fl1, fl2, data_off, data_sz = struct.unpack_from(
                ">IIIIII", table_bytes, off
            )
            entries.append(
                PkgEntry(
                    entry_id=eid,
                    filename_offset=fn_off,
                    flags1=fl1,
                    flags2=fl2,
                    offset=cnt_base + data_off,
                    size=data_sz,
                )
            )

    return content_id, content_type, entries, is_ps5_container


def parse_pkg_file(filepath: str) -> PkgMetadata:
    """Inspect a `.pkg` file and extract metadata + artwork offsets."""
    path = Path(filepath)
    st = path.stat()
    pkg_id = _make_pkg_id(str(path))
    fallback_title = path.stem.replace("_", " ").strip() or path.name

    meta = PkgMetadata(
        id=pkg_id,
        filename=path.name,
        filepath=str(path.resolve()),
        size_bytes=st.st_size,
        mtime=st.st_mtime,
        title=fallback_title,
    )

    try:
        with path.open("rb") as f:
            content_id, _content_type, entries, is_ps5_container = _read_pkg_entries(f, st.st_size)
            if is_ps5_container:
                meta.platform = "PS5"
                meta.category = "PS5 Game"
            if content_id:
                meta.content_id = content_id
                prefix = content_id[:2].upper()
                meta.region = REGION_MAP.get(prefix, "")
                # Extract title_id from content_id e.g. UP0001-CUSA12345_00-...
                if "-" in content_id:
                    part = content_id.split("-", 1)[1]
                    meta.title_id = part.split("_", 1)[0]

            for entry in entries:
                if entry.offset + entry.size > st.st_size or entry.size == 0:
                    continue

                if entry.entry_id == ENTRY_ID_PARAM_SFO and entry.size <= 1024 * 1024:
                    f.seek(entry.offset)
                    sfo = parse_param_sfo(f.read(entry.size))
                    if sfo:
                        meta.title = str(sfo.get("TITLE") or meta.title).strip()
                        meta.title_id = str(sfo.get("TITLE_ID") or meta.title_id).strip()
                        meta.content_id = str(
                            sfo.get("CONTENT_ID") or meta.content_id
                        ).strip()
                        meta.version = str(sfo.get("VERSION") or "").strip()
                        meta.app_version = str(sfo.get("APP_VER") or "").strip()
                        meta.system_version = _format_sys_ver(sfo.get("SYSTEM_VER"))
                        cat_code = str(sfo.get("CATEGORY") or "").lower().strip()
                        meta.category_code = cat_code
                        meta.category = CATEGORY_LABELS.get(cat_code, "Game")
                        meta.platform = (
                            "PS5"
                            if meta.title_id.upper().startswith("PPSA")
                            else "PS4"
                        )
                        if meta.title_id.upper().startswith(("CUSA", "PPSA")) is False and meta.title_id:
                            if meta.category == "Game":
                                meta.category = "Homebrew"

                elif entry.entry_id in (ENTRY_ID_PARAM_JSON, ENTRY_ID_PARAM_JSON_ALT) and entry.size <= 2 * 1024 * 1024:
                    f.seek(entry.offset)
                    pj = parse_param_json(f.read(entry.size))
                    if pj and any(k in pj for k in ("titleId", "localizedParameters", "contentId", "applicationCategoryType")):
                        meta.platform = "PS5"
                        meta.title_id = str(pj.get("titleId") or meta.title_id).strip()
                        meta.content_id = str(
                            pj.get("contentId") or meta.content_id
                        ).strip()
                        meta.app_version = str(
                            pj.get("contentVersion") or meta.app_version
                        ).strip()
                        meta.version = str(
                            pj.get("masterVersion") or meta.version
                        ).strip()
                        req_fw = pj.get("requiredSystemSoftwareVersion") or pj.get("sdkVersion")
                        if req_fw:
                            meta.system_version = _format_sys_ver(req_fw)
                        loc = pj.get("localizedParameters", {})
                        if isinstance(loc, dict):
                            default_lang = loc.get("defaultLanguage", "en-US")
                            lang_block = (
                                loc.get(default_lang)
                                or loc.get("en-US")
                                or next((v for v in loc.values() if isinstance(v, dict) and v.get("titleName")), {})
                            )
                            if isinstance(lang_block, dict) and lang_block.get("titleName"):
                                meta.title = str(lang_block["titleName"]).strip()
                        cat = str(pj.get("applicationCategoryType", "")).lower()
                        if "homebrew" in cat:
                            meta.category = "Homebrew"
                        else:
                            meta.category = "PS5 Game"

                elif entry.entry_id == ENTRY_ID_ICON0_PNG and entry.size <= 8 * 1024 * 1024:
                    f.seek(entry.offset)
                    sig = f.read(8)
                    if sig.startswith(b"\x89PNG\r\n\x1a\n") or sig.startswith(b"\xff\xd8\xff"):
                        meta.has_icon = True
                        meta.icon_offset = entry.offset
                        meta.icon_size = entry.size

                elif entry.entry_id in (ENTRY_ID_PIC1_PNG, ENTRY_ID_PS5_PIC0_PNG) and entry.size <= 24 * 1024 * 1024:
                    f.seek(entry.offset)
                    sig = f.read(8)
                    if sig.startswith(b"\x89PNG\r\n\x1a\n") or sig.startswith(b"\xff\xd8\xff"):
                        meta.has_banner = True
                        meta.banner_offset = entry.offset
                        meta.banner_size = entry.size

    except Exception as exc:
        # Keep the file visible in the catalog even if its header is unusual
        meta.extra["parse_warning"] = str(exc)

    return meta


def extract_pkg_blob(filepath: str, offset: int, size: int) -> bytes:
    """Read an embedded artwork/asset slice directly from a `.pkg` file."""
    with open(filepath, "rb") as f:
        f.seek(offset)
        return f.read(size)


def scan_directories(directories: List[str]) -> List[PkgMetadata]:
    """Recursively scan configured folders for `.pkg` files."""
    seen: set[str] = set()
    items: List[PkgMetadata] = []

    for raw_dir in directories:
        if not raw_dir:
            continue
        root = Path(raw_dir).expanduser()
        if not root.exists() or not root.is_dir():
            continue
        for dirpath, _dirnames, filenames in os.walk(root):
            for fname in filenames:
                if not fname.lower().endswith(".pkg"):
                    continue
                full = os.path.abspath(os.path.join(dirpath, fname))
                norm = os.path.normcase(full)
                if norm in seen:
                    continue
                seen.add(norm)
                items.append(parse_pkg_file(full))

    items.sort(key=lambda m: m.title.lower())
    return items
