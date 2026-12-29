#!/usr/bin/env python3
"""Prepare private Android APK audio for the PS3 streaming backend.

Reads only the extracted Android data under work/asset-work. It does not use
the Vita runtime or copy game audio into the source/release tree. The generated
PCM and audit live in outputs/fnaf1/audio and work/fnaf1_ps3/docs.
"""
from __future__ import annotations

import argparse
import collections
import concurrent.futures
import glob
import json
import shutil
import subprocess
from pathlib import Path


ROOT = Path(__file__).resolve().parents[3]
EVENT_DIR = ROOT / "work/asset-work/data/events"
SOURCE_AUDIO = ROOT / "work/asset-work/data/audio"
OUT_AUDIO = ROOT / "outputs/fnaf1/audio"
AUDIT_PATH = ROOT / "work/fnaf1_ps3/docs/ANDROID_AUDIO_AUDIT.md"
SPEAKER = -2
PLAY_SAMPLE = 11
PLAY_LOOP = 12
SET_VOLUME = 17
STOP_ALL = 1
STOP_SAMPLE = 6
STOP_CHANNEL = 15


def load_inputs():
    inventory = json.loads((EVENT_DIR / "inventory.json").read_text(encoding="utf-8"))
    frames = {int(row["index"]): row["name"] for row in inventory["frames"]}
    objects = json.loads((ROOT / "work/asset-work/data/scenes/objects.json").read_text(encoding="utf-8"))
    object_names = {int(row["handle"]): row["name"] for row in objects if "handle" in row}
    events = []
    for path in sorted(EVENT_DIR.glob("[0-9][0-9].json")):
        frame = int(path.stem)
        data = json.loads(path.read_text(encoding="utf-8"))
        for group_index, group in enumerate(data.get("groups", [])):
            for action in group.get("actions", []):
                if action.get("object_type") == SPEAKER and action.get("opcode") in (
                    PLAY_SAMPLE, PLAY_LOOP, SET_VOLUME, STOP_ALL, STOP_SAMPLE, STOP_CHANNEL
                ):
                    events.append((frame, group_index, group, action))
    return frames, object_names, events


def decode_expr(payload_hex: str):
    """Decode the leading constant stored in Android expression records."""
    try:
        raw = bytes.fromhex(payload_hex)
    except ValueError:
        return "?"
    if len(raw) < 12:
        return "?"
    return int.from_bytes(raw[8:12], "little", signed=True)


def sample_id(action):
    for param in action.get("parameters", []):
        if param.get("code") == 6:
            raw = bytes.fromhex(param["payload_hex"])
            return int.from_bytes(raw[:2], "little")
    return None


def channel_values(action):
    return [decode_expr(param.get("payload_hex", ""))
            for param in action.get("parameters", []) if param.get("code") == 22]


def condition_text(group, object_names):
    result = []
    for condition in group.get("conditions", []):
        object_type = condition.get("object_type")
        object_info = condition.get("object_info")
        label = "System" if object_type in (-1, -2, -3, -4, -5, -6) else object_names.get(object_info, f"object#{object_info}")
        params = ",".join(f"{p.get('code')}={p.get('payload_hex','')}" for p in condition.get("parameters", []))
        result.append(f"{label}[type={object_type},op={condition.get('opcode')},info={object_info}{';' + params if params else ''}]")
    return " AND ".join(result) if result else "(no conditions)"


def build_audit(frames, object_names, events, out_path):
    counts = collections.Counter(action.get("opcode") for _, _, _, action in events)
    samples = collections.defaultdict(lambda: {"channels": collections.Counter(), "where": []})
    rows = []
    for frame, group_index, group, action in events:
        opcode = int(action["opcode"])
        frame_name = frames.get(frame, f"frame {frame}")
        conditions = condition_text(group, object_names).replace("|", "\\|")
        if opcode in (PLAY_SAMPLE, PLAY_LOOP):
            sid = sample_id(action)
            channels = channel_values(action)
            channel = channels[0] if channels else "?"
            samples[sid]["channels"][channel] += 1
            samples[sid]["where"].append((frame, group_index, opcode, channel, conditions))
            rows.append((frame, group_index, f"Play+loop s{sid:04d}" if opcode == PLAY_LOOP else f"Play s{sid:04d}", str(channel), conditions))
        elif opcode == SET_VOLUME:
            values = channel_values(action)
            rows.append((frame, group_index, "Set channel volume", ", ".join(map(str, values)), conditions))
        else:
            rows.append((frame, group_index, {STOP_ALL: "Stop all channels", STOP_SAMPLE: "Stop sample", STOP_CHANNEL: "Stop channel"}[opcode], "—", conditions))

    used_ids = sorted(samples)
    md = [
        "# Android APK audio event audit",
        "",
        "Source of truth: decoded Clickteam Android event records from the user's extracted APK in `work/asset-work/data/events/*.json`; sample files are from `work/asset-work/data/audio/`. This audit parses event records and does not run the Android app. No Vita event behavior or runtime code is used.",
        "",
        "The Android speaker object is `object_type=-2`. Event action opcodes: 11 = play sample, 12 = play and loop sample, 17 = set channel volume, 1 = stop all, 6 = stop sample, 15 = stop channel. Sample/channel expressions are taken from the action parameter records; frame and group numbers point to the original APK event tables. Conditions below preserve the decoded object, opcode, and parameter bytes so their logic can be checked against the source data rather than guessed.",
        "",
        f"Audio actions found: {sum(counts.values())} total — " + ", ".join(f"opcode {op}: {counts[op]}" for op in sorted(counts)),
        f"Distinct samples triggered: {len(used_ids)} (`{', '.join(f'{sid:02d}' for sid in used_ids)}`). The port converter emits those as 48 kHz stereo signed-16 PCM, explicitly decoded as little-endian by the PS3 mixer. Samples 48–54 do not appear in any Android play/loop action.",
        "",
        "## Sample map",
        "",
        "Every used sample is listed below with all event frames, group IDs, channels, action type, and original conditions.",
        "",
        "| Sample | Android channel(s) | Event groups |",
        "|---:|---|---|",
    ]
    for sid in used_ids:
        grouped = collections.defaultdict(list)
        for frame, group_index, opcode, channel, conditions in samples[sid]["where"]:
            label = frames.get(frame, f"frame {frame}")
            grouped[(frame, label)].append(f"G{group_index} / ch {channel} / {'loop' if opcode == PLAY_LOOP else 'one-shot'}")
        where = "; ".join(f"{label}: {', '.join(records)}" for (_, label), records in sorted(grouped.items()))
        channels = ", ".join(str(ch) for ch in sorted(samples[sid]["channels"], key=lambda x: str(x)))
        md.append(f"| {sid:02d} (`s{sid:04d}`) | {channels} | {where} |")

    md += ["", "## Event-by-event conditions", "", "| Frame | Group | Android action | Channel / expression | Source conditions |", "|---|---:|---|---|---|"]
    for frame, group_index, action, channel, conditions in sorted(rows, key=lambda row: (row[0], row[1], row[2])):
        frame_name = frames.get(frame, f"frame {frame}").replace("|", "\\|")
        md.append(f"| {frame_name} | {group_index} | {action} | {channel} | {conditions} |")
    md += [
        "",
        "## Event interpretation notes",
        "",
        "- Scene 06 (`06-Main Room`) contains the gameplay channels: room loops, light/door responses, monitor sounds, camera cuts, movement footsteps, kitchen audio, rare intruder sounds, Freddy's music/entry sounds, power-out sequence, phone calls, and room ambience. The exact event conditions are in the per-group table above.",
        "- Scene 04 (`04-title`) supplies title music and menu feedback. Scene 05 (`05-what day`) supplies the night-card cue. Scene 09 (`09-next day`) supplies the win/next-night and cheer cues. Scene 21 (`21-Unlocks`) contains unlock-menu feedback. Scene 18 (`18-creepy end`) supplies the creepy-ending sting. Scene 07/08 supply the game-over/power-out short effects.",
        "- Main-room loops and dynamic volume actions remain distinct by Android channel. A PS3 channel corresponds to a separate streamed voice; a new sound on that channel replaces its current sound, `-1` closes that channel, and `-2` changes the active voice volume.",
        "- This is a data audit, not a claim that every Android event expression has been reimplemented as game logic. It serves as the checklist for matching each event's runtime condition in the port.",
        "",
    ]
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text("\n".join(md), encoding="utf-8")
    return used_ids


def convert_one(ffmpeg: str, sid: int, source: Path, target: Path):
    command = [ffmpeg, "-hide_banner", "-loglevel", "error", "-nostdin", "-y",
               "-i", str(source), "-map", "0:a:0", "-vn", "-ar", "48000", "-ac", "2",
               "-f", "s16le", "-acodec", "pcm_s16le", str(target)]
    subprocess.run(command, check=True, capture_output=True, text=True)
    return sid, target.stat().st_size


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ffmpeg", default=shutil.which("ffmpeg"), help="ffmpeg executable (defaults to PATH)")
    parser.add_argument("--audit-only", action="store_true", help="write the event audit without converting audio")
    args = parser.parse_args()
    frames, object_names, events = load_inputs()
    ids = build_audit(frames, object_names, events, AUDIT_PATH)
    print(f"Wrote Android source audit: {AUDIT_PATH}")
    if args.audit_only:
        return
    if not args.ffmpeg:
        raise SystemExit("ffmpeg was not found; use --ffmpeg <path>")
    OUT_AUDIO.mkdir(parents=True, exist_ok=True)
    tasks = []
    for sid in ids:
        sources = sorted(SOURCE_AUDIO.glob(f"s{sid:04d}.*"))
        if len(sources) != 1:
            raise SystemExit(f"Expected one Android source for sample {sid}, found {sources}")
        target = OUT_AUDIO / f"s{sid:04d}.pcm"
        tasks.append((sid, sources[0], target))
    total = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=3) as pool:
        futures = [pool.submit(convert_one, args.ffmpeg, sid, source, target)
                   for sid, source, target in tasks]
        for future in concurrent.futures.as_completed(futures):
            sid, size = future.result()
            total += size
            print(f"Prepared s{sid:04d}.pcm ({size:,} bytes)")
    print(f"Prepared {len(ids)} Android samples ({total:,} PCM bytes) in {OUT_AUDIO}")


if __name__ == "__main__":
    main()
