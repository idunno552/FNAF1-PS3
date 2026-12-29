"""Build original-size and versioned 2x Android title string textures."""
import json
import struct
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parents[3]
FONT = Path("C:/Windows/Fonts/consola.ttf")
SOURCE = ROOT / "work/prepared/fnaf1/ui"
DESTINATIONS = [SOURCE, ROOT / "outputs/fnaf1/ui"]


def main():
    manifest = json.loads((SOURCE / "manifest.json").read_text(encoding="utf-8"))
    entries = {entry["handle"]: entry for entry in manifest["textures"]}
    strings = {**{h: 8 for h in range(7000, 7006)}, 7007: 8, 7008: 10}
    font = ImageFont.truetype(str(FONT), 18)
    font_2x = ImageFont.truetype(str(FONT), 36)
    for handle, flags in strings.items():
        entry = entries[handle]
        text = entry["text"]
        for out_handle, factor, selected_font in ((handle, 1, font), (handle + 50, 2, font_2x)):
            width, height = entry["width"] * factor, entry["height"] * factor
            image = Image.new("RGBA", (width, height), (0, 0, 0, 0))
            draw = ImageDraw.Draw(image)
            box = draw.multiline_textbbox((0, 0), text, font=selected_font, spacing=2 * factor)
            text_width, text_height = box[2] - box[0], box[3] - box[1]
            align = flags & 3
            x = (width - text_width) / 2 if align == 1 else width - text_width if align == 2 else 0
            y = (height - text_height) / 2 if flags & 8 else 0
            draw.multiline_text((x - box[0], y - box[1]), text, font=selected_font,
                                fill=(255, 255, 255, 255), spacing=2 * factor,
                                align="center" if align == 1 else "right" if align == 2 else "left")
            data = struct.pack("<4sHHI", b"FSPI", width, height, 0) + image.tobytes()
            for directory in DESTINATIONS:
                directory.mkdir(parents=True, exist_ok=True)
                (directory / f"{out_handle:04d}.rgba").write_bytes(data)
    print(f"Wrote {len(strings)} original-size and {len(strings)} 2x title text textures.")


if __name__ == "__main__":
    main()
