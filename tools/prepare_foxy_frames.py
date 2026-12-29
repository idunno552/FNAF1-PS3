"""Make compact PS3 copies of the private APK's Foxy camera-run frames."""
import struct
import re
from pathlib import Path

from PIL import Image

ROOT = Path(__file__).resolve().parents[3]
SPRITES = ROOT / "outputs/fnaf1/sprites"
FIRST_IMAGE = 265
LAST_IMAGE = 297
FIRST_CACHE_HANDLE = 8000
MAX_WIDTH = 320


def main():
    generated = ROOT / "work/fnaf1_ps3/generated/generated_scene_data.h"
    source_text = generated.read_text(encoding="utf-8")
    match = re.search(r"object_51_a51_d0\[\]\s*=\s*\{([^}]+)\}", source_text)
    if not match:
        raise ValueError("Foxy run frame table not found")
    image_handles = sorted({int(value) for value in match.group(1).split(",") if value.strip()})
    for image_handle in image_handles:
        if image_handle <= FIRST_IMAGE:
            continue
        source = SPRITES / f"{image_handle:04d}.rgba"
        data = source.read_bytes()
        if data[:4] != b"FSPI":
            raise ValueError(f"Bad FSPI header: {source}")
        _, width, height, flags = struct.unpack("<4sHHI", data[:12])
        image = Image.frombytes("RGBA", (width, height), data[12:])
        target_width = min(MAX_WIDTH, width)
        target_height = max(1, round(height * target_width / width))
        image = image.resize((target_width, target_height), Image.Resampling.LANCZOS)
        cache_handle = FIRST_CACHE_HANDLE + image_handle
        target = SPRITES / f"{cache_handle:04d}.rgba"
        target.write_bytes(struct.pack("<4sHHI", b"FSPI", target_width, target_height, flags) + image.tobytes())
    print(f"Wrote {len([h for h in image_handles if h > FIRST_IMAGE])} compact Foxy run frames.")


if __name__ == "__main__":
    main()
