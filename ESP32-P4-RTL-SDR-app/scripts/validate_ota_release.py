"""Offline RF Scope app-binary validator. Never writes any hardware.

This is deliberately independent of the ESP-IDF runtime validator. Its output
can accompany releases, and rejects a merged/factory image or wrong target
before anyone attempts a Wi-Fi update.
"""
from __future__ import annotations
import argparse
import hashlib
import json
import struct
from pathlib import Path

TAG = b"RF_SCOPE_WAVESHARE_P4_LCD5_OTA_PROTOCOL_1"
MAX_SIZE = 0x600000


def validate(data: bytes, require_tag: bool = True) -> dict:
    if not 288 <= len(data) <= MAX_SIZE:
        raise ValueError("Application must fit the 6 MiB inactive slot")
    if data[0] != 0xE9 or not 1 <= data[1] <= 16:
        raise ValueError("Not an ESP application image; do not upload a merged/factory binary")
    chip = struct.unpack_from("<H", data, 12)[0]
    if chip != 0x12:
        raise ValueError(f"Wrong ESP chip ID {chip:#x}; expected ESP32-P4 0x12")
    if data[23] != 1:
        raise ValueError("Application must contain an appended SHA-256 image hash")
    offset, checksum = 24, 0xEF
    segments = []
    for index in range(data[1]):
        if offset + 8 > len(data):
            raise ValueError("Truncated segment header")
        address, size = struct.unpack_from("<II", data, offset)
        offset += 8
        if offset + size > len(data):
            raise ValueError("Truncated segment data")
        block = data[offset:offset+size]
        if not index:
            if len(block) < 256 or struct.unpack_from("<I", block)[0] != 0xABCD5432:
                raise ValueError("First segment has no application descriptor")
            version = block[16:48].split(b"\0", 1)[0].decode("utf-8", "replace")
            project = block[48:80].split(b"\0", 1)[0].decode("utf-8", "replace")
            build = " ".join(block[start:end].split(b"\0", 1)[0].decode("utf-8", "replace") for start, end in ((96, 112), (80, 96))).strip()
            elf_sha256 = block[144:176].hex()
        for value in block:
            checksum ^= value
        segments.append({"address": f"0x{address:x}", "size": size})
        offset += size
    checksum_offset = (offset + 15) // 16 * 16 - 1
    # Checksum always occupies the last byte of a 16-byte block, with at least
    # one byte after the final segment (including when it ends on a boundary).
    if checksum_offset < offset:
        checksum_offset += 16
    if checksum_offset + 33 != len(data):
        raise ValueError("Truncated image or extra trailing/factory image bytes")
    if data[checksum_offset] != checksum:
        raise ValueError("ESP segment XOR checksum mismatch")
    if hashlib.sha256(data[:checksum_offset+1]).digest() != data[checksum_offset+1:]:
        raise ValueError("Appended image SHA-256 mismatch")
    if require_tag and TAG not in data:
        raise ValueError("Missing this board's protected OTA compatibility/health protocol")
    return {"size": len(data), "sha256": hashlib.sha256(data).hexdigest(), "chip": "ESP32-P4", "project": project, "version": version, "build": build, "elf_sha256": elf_sha256, "ota_protocol": 1 if TAG in data else None, "segments": segments}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--allow-legacy", action="store_true", help="Inspect a baseline without the protected OTA marker; it cannot be uploaded through this updater")
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    try:
        report = validate(args.binary.read_bytes(), not args.allow_legacy)
    except (OSError, ValueError) as error:
        parser.exit(1, f"Invalid release: {error}\n")
    text = json.dumps(report, indent=2)
    print(text)
    if args.output:
        args.output.write_text(text + "\n", encoding="utf-8")
