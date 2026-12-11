## Notes

Copy the contents of your own decrypted US PS Vita game folder
(`PCSE00899`, v01.00) into `ports/odinsphere/gamedata/`. Launch **Odin
Sphere Leifthrasir** from Ports. Saves are stored in `ports/odinsphere/save/`.
R36S performance tuning is ongoing.

Saves are backed up to `ports/odinsphere/save-backups/` before the game
overwrites them (at most one every two minutes, last 10 kept), and on demand
with Select + L1 + R1. To restore or import a save, copy a backup folder (or
a folder holding `OS2SAVEFILE00.DAT`) into `ports/odinsphere/save-import/`
and launch the game: the current save is backed up first.

Before the first launch, the port builds a texture cache from your game
files, which takes about a minute. After the first clean exit it may spend
up to two more minutes adding textures it saw during play. Delete `ports/odinsphere/texturecache/`
to rebuild it, or set `DCRT_ETC2_AUTO=0` in the launcher environment to
disable automatic texture caching.

Thanks to Vanillaware and Atlus for the game, and AeolusUX for OSRT and
the dcrt components it builds on. [Runtime source and build instructions](https://github.com/AeolusUX/odinsphere-r36s)

## Controls

The buttons keep the Vita's positions.

| Control | Action |
| --- | --- |
| D-pad | Vita D-pad |
| Left stick | Vita left stick |
| Right stick | Vita right stick |
| Hold L2 + D-pad | Steer the Vita left stick |
| Hold R2 + face buttons | Steer the Vita right stick (top/up, bottom/down, left/left, right/right) |
| A (right face button) | Circle |
| B (bottom face button) | Cross |
| X (top face button) | Triangle |
| Y (left face button) | Square |
| L1 | L |
| R1 | R |
| Select | Select |
| Start | Start |
| Select + Start | Quit |
| Select + L1 + R1 (hold 1 s) | Back up the save |

There is no touch screen, so touch controls are not available.

## Settings

`settings.txt` in the port folder is made on the first launch. It starts with a comment that lists every setting.

- `performance=1` (default): renders at 0.55 of the Vita's resolution, for speed.
- `performance=0`: renders at the size the screen shows (never below 0.55), sharper and slower.
- `audio_buffer=2048` (or 4096): a bigger sound buffer, if the sound crackles.
- `background_textures=1`: every texture in the texture cache loads in the background, not only the big ones. Fewer short stutters when a new scene starts, but a sprite can show up a moment late. The default is 0.

For bug reports: `egl_check=1` tests the GPU libraries before the window
opens, `trace_input=1` logs every button press, and `audio_dump=1` records
the first 5 minutes of sound to `audio.wav`.

## Reporting problems

Each launch writes `ports/odinsphere/log.txt`: your device, firmware, the
runtime build, any errors, and an fps and RAM summary when the game exits
(also saved alone in `ports/odinsphere/perf.txt`). Quit with Select + Start
so the summary is written, then attach `log.txt` to a new issue at
https://github.com/AeolusUX/odinsphere-r36s/issues and say which part of the
game you were in. The log has no game data in it.
