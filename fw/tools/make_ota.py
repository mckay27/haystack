#!/usr/bin/env python3
"""Package an ESP-IDF app binary as a Zigbee OTA Upgrade file (ZCL spec 11.4)
and optionally write a Zigbee2MQTT-style index.json that ZHA can read with a
`z2m` (index URL) or `z2m_local` (index file on the HA host) OTA provider.

Manufacturer code, image type and board are read from the build's
sdkconfig.json so they always match what the firmware reports; the file version
is derived from version.txt exactly as CMakeLists.txt does. Each board has its
own image type, so ZHA only offers a board the image built for it.

    python tools/make_ota.py                          # build/haystack-<board>-<ver>.ota
    python tools/make_ota.py --build-dir build-rev2 --index dist/index.json \
        --url-base https://github.com/<owner>/<repo>/releases/download/fw-v<ver>

--index merges into an existing index.json, replacing the entry with the same
manufacturer code and image type, so one index can list every board.
"""

import argparse
import hashlib
import json
import re
import struct
import sys
from pathlib import Path

FW_DIR = Path(__file__).resolve().parent.parent

OTA_FILE_ID = 0x0BEEF11E
OTA_HEADER_VERSION = 0x0100
OTA_HEADER_LEN = 56
ZIGBEE_STACK_PRO = 0x0002
TAG_UPGRADE_IMAGE = 0x0000


def file_version(semver: str) -> int:
    m = re.fullmatch(r"(\d+)\.(\d+)\.(\d+)", semver.strip())
    if not m:
        sys.exit(f"version.txt must be MAJOR.MINOR.PATCH, got {semver!r}")
    major, minor, patch = (int(g) for g in m.groups())
    if max(major, minor, patch) > 255:
        sys.exit("each version component must fit in one byte")
    return (major << 24) | (minor << 16) | (patch << 8)


def build_ota(image: bytes, manuf: int, image_type: int, version: int, header_string: str) -> bytes:
    element = struct.pack("<HI", TAG_UPGRADE_IMAGE, len(image)) + image
    total = OTA_HEADER_LEN + len(element)
    hs = header_string.encode("ascii")[:32].ljust(32, b"\0")
    header = struct.pack(
        "<IHHHHHIH32sI",
        OTA_FILE_ID,
        OTA_HEADER_VERSION,
        OTA_HEADER_LEN,
        0x0000,  # field control: no optional fields
        manuf,
        image_type,
        version,
        ZIGBEE_STACK_PRO,
        hs,
        total,
    )
    assert len(header) == OTA_HEADER_LEN
    return header + element


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--build-dir", type=Path, default=FW_DIR / "build")
    ap.add_argument("--bin", type=Path, help="app binary (default: <build-dir>/haystack.bin)")
    ap.add_argument("--out", type=Path, help="output .ota (default: <build-dir>/haystack-<board>-<ver>.ota)")
    ap.add_argument("--index", type=Path, help="also add this image to a Z2M-format index.json (created if missing)")
    ap.add_argument("--url-base", help="URL prefix the .ota will be served from (required with --index)")
    args = ap.parse_args()

    sdkconfig = json.loads((args.build_dir / "config" / "sdkconfig.json").read_text())
    manuf = int(sdkconfig["HAYSTACK_ZB_MANUF_CODE"])
    image_type = int(sdkconfig["HAYSTACK_OTA_IMAGE_TYPE"])
    model = sdkconfig["HAYSTACK_MODEL_ID"]
    manufacturer_name = sdkconfig["HAYSTACK_MANUFACTURER_NAME"]
    board = sdkconfig["HAYSTACK_BOARD_NAME"]

    semver = (FW_DIR / "version.txt").read_text().strip()
    version = file_version(semver)

    bin_path = args.bin or args.build_dir / "haystack.bin"
    image = bin_path.read_bytes()
    header_string = f"{model} {board} {semver}"[:32]
    ota = build_ota(image, manuf, image_type, version, header_string)

    out = args.out or args.build_dir / f"haystack-{board}-{semver}.ota"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(ota)
    print(f"{out}: {board}, {len(ota)} bytes, manuf 0x{manuf:04X}, type 0x{image_type:04X}, version 0x{version:08X}")

    if args.index:
        if not args.url_base:
            sys.exit("--url-base is required with --index")
        entry = {
            "fileName": out.name,
            "fileVersion": version,
            "fileSize": len(ota),
            "url": f"{args.url_base.rstrip('/')}/{out.name}",
            # z2m_local loads `path` relative to index.json instead of downloading `url`.
            "path": out.name,
            "imageType": image_type,
            "manufacturerCode": manuf,
            "sha512": hashlib.sha512(ota).hexdigest(),
            "otaHeaderString": header_string,
            "manufacturerName": [manufacturer_name],
            "modelId": model,
        }
        entries = json.loads(args.index.read_text()) if args.index.exists() else []
        entries = [e for e in entries if (e.get("manufacturerCode"), e.get("imageType")) != (manuf, image_type)]
        entries.append(entry)
        entries.sort(key=lambda e: e["imageType"])
        args.index.parent.mkdir(parents=True, exist_ok=True)
        args.index.write_text(json.dumps(entries, indent=2) + "\n")
        print(f"{args.index}: {len(entries)} entries, {board} -> {entry['url']}")


if __name__ == "__main__":
    main()
