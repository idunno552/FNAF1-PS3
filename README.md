# Five Nights at Freddy's for PS3

An unofficial homebrew port for PlayStation 3. The Night 1 release uses title ID
`FNAF10059`. A homebrew-enabled PS3 or RPCS3 is required. The PKG is in Releases.

## Default controls

| Input | Action |
| --- | --- |
| Left stick or D-pad left/right | Look around the office |
| Cross or L1 | Raise or lower the monitor |
| D-pad with monitor up | Switch cameras |
| R1 | Toggle the door on the side in view |
| Square | Toggle the light on that side |
| Triangle | Mute the call when the prompt appears |
| D-pad, Cross, Circle | Navigate menus, confirm, go back |

## Development notes

This is a private development tree. The Vita project informed the native-port
structure; Android APK event records are the behavior and asset source for the
gameplay and audio work. Generated game data and converted assets are private
user data and must not be published.

The PS3 frontend links the platform-independent night simulation to PS3DK's
RSX/GCM and controller APIs. The renderer loads the prepared office background,
door and light sprites, camera backgrounds, camera map art, and animated camera
static from `/app_home/fnaf1/sprites/`. It composes 16-frame door transitions,
doorway light overlays, the smoothed 30 fps 11-frame monitor open/close animation, and a camera
monitor with D-pad camera selection and half-speed feed panning. The kitchen
feed (CAM 6) is dark, matching its audio-only behavior. R1 toggles the
current-side door, Square toggles its light, Cross opens/closes the monitor,
and L1 is an alternate monitor input.
The renderer fits the game's 16:9 view inside the active display mode without
distorting the source image. The in-game HUD now renders the power readout,
usage meter, clock, night number, monitor hint, and phone mute indicator from
the prepared scene art. Debug phase/control text is hidden during gameplay.
Prepared images are private user data and must not be shared or included in a
code release.

The Android display, perspective, vibration, subtitles, forced-subtitle, and
subtitle-language settings are connected to the PS3 renderer and controller.
The private `ui/subtitles.pack` and `ui/subtitles.idx` files are required for
the localized caption masks; keep them beside the prepared UI sprites.

Options and game progress persist in `save.dat` under the detected game-data
root (`/app_home/fnaf1` in RPCS3, or `USRDIR/fnaf1` in an installed PKG). The frontend
loads this 128-byte checksummed profile at startup and writes it after settings,
Custom Night values, or unlock progress changes. It writes a temporary sibling
file before replacing the profile. In the installed PKG, the file is
`/dev_hdd0/game/FNAF10059/USRDIR/fnaf1/save.dat`; delete that file with the game
closed to reset progress and options. It is not a PS3 XMB savedata entry.

Audio is prepared from the extracted Android APK with
`tools/prepare_android_audio.py`. It reads speaker actions from
`work/asset-work/data/events/`, writes the source-event audit to
`docs/ANDROID_AUDIO_AUDIT.md`, and converts every used sample into 48 kHz
stereo signed-16 PCM under `outputs/fnaf1/audio/`. Install that private folder
at `/app_home/fnaf1/audio/` beside `sprites/` and `ui/`. The PS3 frontend
streams the PCM through `cellAudio` using Android channel numbers; it does not
load the 235 MB audio pack into RAM. The audit records all 281 speaker actions
with their source frame, group, channel, and condition data. Samples 48–54 do
not appear in any Android play/loop event and are not converted.

The SELF is copied to workspace `outputs/fnaf1_ps3_frontend.self` for manual
RPCS3 boot. Custom Night uses the original Android scene 15 layout and prepared
art overlay at `outputs/fnaf1/ui/custom_night.rgba`; copy that file to
`/app_home/fnaf1/ui/custom_night.rgba` alongside the private prepared sprites.
It reuses the office texture allocation at runtime, so the art does not add to
startup RSX memory use. Further polish and on-device verification remain.
The live AI numbers use the original digit sprites and positions, composited
into that same texture only when a value changes.

## Local PS3 package

The final Night 1 build uses `FNAF_FRESH_START=ON` and title ID `FNAF10059`.
The Select shortcut and USB logging are disabled. The PS3DK target is
`fnaf1_ps3_frontend_pkg`. The local output is `outputs/fnaf 1 ps3.pkg`.

This repository is source only. Building requires the local generated headers,
prepared runtime assets and packaging artwork. These files, game audio, saves,
and packages are excluded from version control.
