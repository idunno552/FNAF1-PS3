"""Create compact, private PS3 textures for FNaF jumpscare animations."""
import re
import struct
from pathlib import Path

from PIL import Image, ImageChops, ImageFilter

ROOT = Path(__file__).resolve().parents[3]
SPRITES = ROOT / "outputs/fnaf1/sprites"
GENERATED = ROOT / "work/fnaf1_ps3/generated"
MAX_WIDTH = 960
MAX_HEIGHT = 540
FOXY_SEQUENCE_REVISION = "foxy-canvas-v17"
FOXY_COMPOSITE_HANDLE_BASE = 12000
FOXY_HANDLES = {298, 301, 403, 404, 405, 407, 414, 415, 416, 418,
                422, 423, 424, 425, 426, 427, 428, 299}


def main():
    source_text = (GENERATED / "generated_scares.h").read_text(encoding="utf-8")
    power_text = (GENERATED / "generated_power_out.h").read_text(encoding="utf-8")
    handles = set()
    for body in re.findall(r"static const int scare_\d+\[\]\s*=\s*\{([^}]+)\}", source_text):
        handles.update(int(value) for value in body.split(",") if value.strip())
    power = re.search(r"power_out_frames\[\]\s*=\s*\{([^}]+)\}", power_text)
    if not power:
        raise ValueError("Power-out frame table not found")
    handles.update(int(value) for value in power.group(1).split(",") if value.strip())

    # FSPI isn't a Pillow file type. Android's KYSO sequence mixes two full
    # Main Room keyframes with cropped Foxy-only strips; retain that distinction.
    for image_handle in sorted(handles):
        source = SPRITES / f"{image_handle:04d}.rgba"
        data = source.read_bytes()
        if data[:4] != b"FSPI":
            raise ValueError(f"Bad FSPI header: {source}")
        _, width, height, flags = struct.unpack("<4sHHI", data[:12])
        image = Image.frombytes("RGBA", (width, height), data[12:])
        # The Foxy endpoint shots are 1600x720 world-scene images. Keep their
        # 20:9 shape and downsample them to the 1200x540 room texture footprint;
        # using the generic 960px limit makes the endpoint blurry and can leave
        # a misleading room edge when the camera pans across it.
        if image_handle in (298, 299):
            target_width, target_height = 1200, 540
            image = image.resize((target_width, target_height), Image.Resampling.LANCZOS)
        else:
            scale = min(1.0, MAX_WIDTH / width, MAX_HEIGHT / height)
            target_width = max(1, round(width * scale))
            target_height = max(1, round(height * scale))
            image = image.resize((target_width, target_height), Image.Resampling.LANCZOS)
        if image_handle in FOXY_HANDLES:
            if image_handle in (298, 299):
                pass  # Android's first/last KYSO frames are authored full-room images.
            else:
                # Fusion stores these cropped strips against pure black. The
                # source PNGs have already had the color key flattened to an
                # opaque alpha channel, so recover transparency only for the
                # near-black background connected to the image border. This
                # preserves black details inside Foxy's silhouette.
                strip = image.copy().convert("RGBA")
                pixels = strip.load()
                from collections import deque
                queue = deque()
                seen = bytearray(strip.width * strip.height)
                for x in range(strip.width):
                    queue.append((x, 0))
                    queue.append((x, strip.height - 1))
                for y in range(strip.height):
                    queue.append((0, y))
                    queue.append((strip.width - 1, y))
                while queue:
                    x, y = queue.popleft()
                    idx = y * strip.width + x
                    if seen[idx]:
                        continue
                    seen[idx] = 1
                    r, g, b, _ = pixels[x, y]
                    if max(r, g, b) > 8:
                        continue
                    pixels[x, y] = (r, g, b, 0)
                    if x: queue.append((x - 1, y))
                    if x + 1 < strip.width: queue.append((x + 1, y))
                    if y: queue.append((x, y - 1))
                    if y + 1 < strip.height: queue.append((x, y + 1))
                image = strip
            target_width, target_height = image.size
        target = SPRITES / f"{9000 + image_handle:04d}.rgba"
        target.write_bytes(
            struct.pack("<4sHHI", b"FSPI", target_width, target_height, flags)
            + image.tobytes()
        )

    # Avoid two independently transformed surfaces during Foxy's attack. KYSO
    # frames include rendered office pixels as well as Foxy; compositing those
    # room pixels over the live office made the desk/wall details flicker. Use
    # the office plate as a reference matte and retain only pixels that differ
    # from it, then place the extracted Foxy over one stable office canvas.
    scene_text = (GENERATED / "generated_scene_data.h").read_text(encoding="utf-8")
    image_meta = {
        int(handle): (int(hotspot_x), int(hotspot_y))
        for handle, width, height, hotspot_x, hotspot_y in re.findall(
            r"^\{(\d+),(\d+),(\d+),(-?\d+),(-?\d+)\},?$", scene_text,
            flags=re.MULTILINE)
    }

    def load_prepared(handle):
        blob = (SPRITES / f"{handle:04d}.rgba").read_bytes()
        if blob[:4] != b"FSPI":
            raise ValueError(f"Expected prepared FSPI for image {handle}")
        _, w, h, image_flags = struct.unpack("<4sHHI", blob[:12])
        return Image.frombytes("RGBA", (w, h), blob[12:]), image_flags

    office, office_flags = load_prepared(591)
    if office.size != (1200, 540):
        raise ValueError(f"Unexpected office texture size: {office.size}")
    for image_handle in sorted(FOXY_HANDLES):
        frame, flags = load_prepared(9000 + image_handle)
        if image_handle in (298, 299):
            x = y = 0
        else:
            if image_handle not in image_meta:
                raise ValueError(f"Missing Android hotspot for Foxy frame {image_handle}")
            hotspot_x, hotspot_y = image_meta[image_handle]
            # The source Main Room plate is already camera-origin aligned.
            # KYSO's object create coordinate (51, 8) is relative to that
            # plate's camera origin, so adding it again shifted embedded wall
            # pixels 51x8 source pixels and produced duplicate door geometry.
            # Pixel matching frame 422 to sprite 0591 puts its office patch at
            # source (73, 0), which is exactly (-hotspot_x, -hotspot_y).
            x = round(-hotspot_x * 0.75)
            y = round(-hotspot_y * 0.75)
        # Compare against the room pixels at the frame's camera-origin
        # placement. Intermediates may only cover a narrow strip; pad outside
        # the office image with black so those pixels remain foreground.
        reference = Image.new("RGB", frame.size, (0, 0, 0))
        left, top = max(0, x), max(0, y)
        right, bottom = min(office.width, x + frame.width), min(office.height, y + frame.height)
        if right > left and bottom > top:
            room_crop = office.crop((left, top, right, bottom)).convert("RGB")
            reference.paste(room_crop, (left - x, top - y))
        difference = ImageChops.difference(frame.convert("RGB"), reference)
        dr, dg, db = difference.split()
        foreground = ImageChops.lighter(ImageChops.lighter(dr, dg), db)
        # Small source/render noise belongs to the room. The stronger threshold
        # also removes faint monitor/desk reflections in full-room endpoint
        # frames; a 7px max filter bridges dark pixels inside Foxy's silhouette
        # so the office doorway cannot show through him.
        foreground = foreground.point(
            lambda value: 0 if value <= 40 else 255 if value >= 96
            else (value - 40) * 255 // 56).filter(ImageFilter.MaxFilter(7))
        frame.putalpha(ImageChops.multiply(frame.getchannel("A"), foreground))
        if image_handle in (298, 299):
            # The endpoint renders have Foxy confined to the left side. Their
            # residual matte outside x=400 is room content (desk electronics
            # and screen glints), not character pixels. Keep those objects
            # exclusively on the live office pass to avoid endpoint flashes.
            endpoint_alpha = frame.getchannel("A")
            # The final endpoint's right ear reaches farther right than the
            # opening endpoint. Keep its complete ear while still excluding
            # the monitor and desk reflections from the live-office overlay.
            endpoint_cutoff = 480 if image_handle == 299 else 400
            endpoint_alpha.paste(0, (endpoint_cutoff, 0, frame.width, frame.height))
            frame.putalpha(endpoint_alpha)
        # The runtime draws the live office once, then this transparent frame
        # as a full-screen overlay. Do not bake the room into every animation
        # frame: doing so caused the wall/desk plate to flicker over itself.
        canvas = Image.new("RGBA", (1200, 540), (0, 0, 0, 0))
        canvas.alpha_composite(frame, (x, y))
        frame = canvas
        if frame.size != (1200, 540):
            raise ValueError(f"Unexpected Foxy canvas size for {image_handle}: {frame.size}")
        target = SPRITES / f"{FOXY_COMPOSITE_HANDLE_BASE + image_handle:05d}.rgba"
        target.write_bytes(
            struct.pack("<4sHHI", b"FSPI", 1200, 540, flags or office_flags)
            + frame.tobytes()
        )
    (SPRITES.parent / "foxy_sequence_version.txt").write_text(
        FOXY_SEQUENCE_REVISION + "\n", encoding="ascii")
    print(f"Wrote {len(handles)} compact private jumpscare textures.")


if __name__ == "__main__":
    main()
