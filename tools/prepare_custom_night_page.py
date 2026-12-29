"""Compose Android scene 15's static Custom Night art into one RGBA overlay.

The PS3 displays this as one 960x540 image in the already allocated office
texture. Keeping it as a single overlay avoids allocating another RSX texture
for every menu sprite.
"""
import json
import struct
from pathlib import Path

from PIL import Image

ROOT = Path(__file__).resolve().parents[3]
DATA = ROOT / "work/asset-work/data"
SPRITES = ROOT / "outputs/fnaf1/sprites"
OUT = ROOT / "outputs/fnaf1/ui/custom_night.rgba"
WIDTH, HEIGHT = 960, 540
SCALE = 0.75

# Android scene 15 objects that are static art. AI counters and the cursor are
# live UI and remain dynamic in the PS3 renderer.
ART_OBJECTS = {
    180, 181, 182, 183, 184, 185, 186, 187, 188, 189, 190,
    191, 192, 193, 194, 195, 197, 198, 199, 200, 202,
}


def read_sprite(handle: int) -> Image.Image:
    path = SPRITES / f"{handle:04d}.rgba"
    raw = path.read_bytes()
    if len(raw) < 12 or raw[:4] != b"FSPI":
        raise ValueError(f"Invalid FSPI sprite: {path}")
    width, height = struct.unpack_from("<HH", raw, 4)
    if len(raw) != 12 + width * height * 4:
        raise ValueError(f"Bad FSPI payload length: {path}")
    return Image.frombytes("RGBA", (width, height), raw[12:])


def main() -> None:
    scene = json.loads((DATA / "scenes/14.json").read_text(encoding="utf-8"))
    objects = json.loads((DATA / "scenes/objects.json").read_text(encoding="utf-8"))
    report = json.loads((DATA / "report.json").read_text(encoding="utf-8"))
    object_by_id = {item["handle"]: item for item in objects}
    image_by_id = {item["handle"]: item for item in report["images"]}
    canvas = Image.new("RGBA", (WIDTH, HEIGHT), (0, 0, 0, 0))

    instances = sorted(scene["instances"], key=lambda item: item["layer"])
    for instance in instances:
        object_id = instance["object_info"]
        if object_id not in ART_OBJECTS:
            continue
        item = object_by_id[object_id]
        if item.get("backdrop"):
            handle = item["backdrop"]["image"]
            hotspot_x = hotspot_y = 0
        else:
            directions = item.get("common", {}).get("animations", [])
            if not directions:
                continue
            handle = directions[0]["directions"][0]["images"][0]
            hotspot_x, hotspot_y = image_by_id[handle]["hotspot"]

        # The prepared FSPI sprites are already resampled to 75% by the data
        # converter. Scale only scene positions and unscaled image hotspots.
        image = read_sprite(handle)
        x = round((instance["x"] - hotspot_x) * SCALE)
        y = round((instance["y"] - hotspot_y) * SCALE) + 2
        canvas.alpha_composite(image, (x, y))

    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_bytes(struct.pack("<4sHHI", b"FSPI", WIDTH, HEIGHT, 0) + canvas.tobytes())
    print(f"Wrote Android scene 15 art overlay: {OUT} ({OUT.stat().st_size} bytes)")


if __name__ == "__main__":
    main()
