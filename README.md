# Five Nights at Freddy's for PS3

An unofficial homebrew port for PlayStation 3. The Night 1 release uses title ID
`FNAF10059`. A homebrew-enabled PS3 is required. The PKG is in Releases.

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


## Local PS3 package

The final Night 1 build uses `FNAF_FRESH_START=ON` and title ID `FNAF10059`.
The Select shortcut and USB logging are disabled. The PS3DK target is
`fnaf1_ps3_frontend_pkg`. The local output is `outputs/fnaf 1 ps3.pkg`.

This repository is source only. Building requires the local generated headers,
prepared runtime assets and packaging artwork. These files, game audio, saves,
and packages are excluded from version control.
