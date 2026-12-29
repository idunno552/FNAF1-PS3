#!/usr/bin/env python3
"""Losslessly zlib-compress prepared FSPI payloads in the private PKG staging tree."""

from __future__ import annotations

import pathlib
import hashlib
from io import BytesIO
import struct
import sys
import zlib

from PIL import Image


def best_deflate(payload: bytes) -> bytes:
    candidates = []
    for strategy in (zlib.Z_DEFAULT_STRATEGY, zlib.Z_FILTERED, zlib.Z_RLE,
                     zlib.Z_HUFFMAN_ONLY):
        compressor = zlib.compressobj(9, zlib.DEFLATED, 15, 9, strategy)
        candidates.append(compressor.compress(payload) + compressor.flush())
    return min(candidates, key=len)


def main() -> int:
    if len(sys.argv) != 2:
        raise SystemExit("usage: compress_pkg_images.py <staged-fnaf1-directory>")
    root = pathlib.Path(sys.argv[1])
    if not root.is_dir():
        raise SystemExit(f"staging directory not found: {root}")
    before = after = count = 0
    for path in root.rglob("*.rgba"):
        raw = path.read_bytes()
        if len(raw) < 12:
            raise SystemExit(f"invalid sprite header: {path}")
        magic, width, height, flags = struct.unpack_from("<4sHHI", raw)
        if magic not in (b"FSPI", b"FSPZ", b"FSP3", b"FSPN"):
            raise SystemExit(f"invalid FSPI payload: {path}")
        if magic == b"FSPI" and len(raw) != 12 + width * height * 4:
            raise SystemExit(f"invalid FSPI payload: {path}")
        if magic == b"FSPN":
            try:
                with Image.open(BytesIO(raw[12:])) as image:
                    image.verify()
                    if image.size != (width, height):
                        raise SystemExit(f"invalid PNG dimensions: {path}")
            except Exception as exc:
                raise SystemExit(f"invalid PNG payload: {path}: {exc}")
            before += len(raw)
            after += len(raw)
            count += 1
            continue
        payload = raw[12:]
        if magic in (b"FSPZ", b"FSP3"):
            payload = zlib.decompress(payload)
        if magic == b"FSP3":
            if len(payload) != width * height * 3:
                raise SystemExit(f"invalid RGB payload: {path}")
            rgb = payload
        elif len(payload) == width * height * 4:
            opaque = True
            for alpha in payload[3::4]:
                if alpha != 255:
                    opaque = False
                    break
            if opaque:
                rgb = bytearray(width * height * 3)
                rgb[0::3] = payload[0::4]
                rgb[1::3] = payload[1::4]
                rgb[2::3] = payload[2::4]
                output = struct.pack("<4sHHI", b"FSP3", width, height, flags) + best_deflate(rgb)
                path.write_bytes(output)
                before += len(raw)
                after += len(output)
                count += 1
                continue
        else:
            raise SystemExit(f"invalid decoded payload: {path}")
        mode = "RGB" if magic == b"FSP3" else "RGBA"
        image = Image.frombytes(mode, (width, height), payload)
        png = BytesIO()
        image.save(png, format="PNG", optimize=True, compress_level=9)
        output = struct.pack("<4sHHI", b"FSPN", width, height, flags) + png.getvalue()
        if len(output) < len(raw):
            path.write_bytes(output)
        before += len(raw)
        after += min(len(raw), len(output))
        count += 1
    print(f"Compressed {count} RGBA assets: {before:,} -> {after:,} bytes")
    audio_before = audio_after = audio_count = 0
    audio = root / "audio"
    if audio.is_dir():
        for path in audio.glob("s*.pcm"):
            if path.stem in {"s0000", "s0030", "s0037", "s0041", "s0042", "s0043", "s0044"}:
                continue
            pcm = path.read_bytes()
            packed = zlib.compress(pcm, level=9)
            target = path.with_suffix(".pcz")
            if len(packed) + 8 < len(pcm):
                target.write_bytes(b"PCZ0" + struct.pack("<I", len(pcm)) + packed)
                path.unlink()
                audio_before += len(pcm)
                audio_after += len(packed) + 8
                audio_count += 1
        for path in audio.glob("s*.pcz"):
            raw = path.read_bytes()
            if raw[:4] != b"PCZ0" or len(raw) < 8:
                raise SystemExit(f"invalid compressed PCM: {path}")
            decoded_size = struct.unpack_from("<I", raw, 4)[0]
            pcm = zlib.decompress(raw[8:])
            if len(pcm) != decoded_size:
                raise SystemExit(f"invalid PCM length: {path}")
            # Large tracks need a buffered fallback on hardware. Store one
            # channel only when both signed 16-bit channels match exactly.
            if path.stem in {"s0000", "s0030", "s0037", "s0041", "s0042", "s0043", "s0044"}:
                if pcm[::4] == pcm[2::4] and pcm[1::4] == pcm[3::4]:
                    mono = bytearray(len(pcm) // 2)
                    mono[::2], mono[1::2] = pcm[::4], pcm[1::4]
                    path.with_suffix(".mono").write_bytes(mono)
                else:
                    path.with_suffix(".pcm").write_bytes(pcm)
                path.unlink()
                continue
            output = b"PCZ0" + struct.pack("<I", decoded_size) + best_deflate(pcm)
            if len(output) < len(raw):
                path.write_bytes(output)
            audio_before += len(raw)
            audio_after += min(len(raw), len(output))
            audio_count += 1
    print(f"Compressed {audio_count} PCM assets: {audio_before:,} -> {audio_after:,} bytes")

    # Keep one payload for byte-identical sprite aliases. The PS3 loader has
    # a canonical-handle table for these IDs, so this removes package bytes
    # without changing any decoded pixels or animations.
    sprites = root / "sprites"
    aliases = {}
    if sprites.is_dir():
        for path in sorted(sprites.glob("*.rgba"), key=lambda p: int(p.stem)):
            # The Foxy KYSO canvas frames are addressed directly by source
            # frame ID at runtime. Keep every file even when two adjacent
            # frames happen to have identical pixels; unlike the legacy sprite
            # aliases, these IDs have no runtime canonical-handle mapping.
            if 12000 <= int(path.stem) < 14000:
                continue
            digest = hashlib.sha256(path.read_bytes()).digest()
            if digest in aliases:
                path.unlink()
                aliases[ digest ] += 1
            else:
                aliases[digest] = 0
    removed = sum(aliases.values())
    print(f"Removed {removed} byte-identical sprite copies; decoded assets are unchanged")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
