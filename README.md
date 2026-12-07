<p align="center">
  <img src="docs/logo.png" alt="OSRT for Linux handhelds" width="600">
</p>

# OSRT: Odin Sphere Leifthrasir Vita runtime for Linux handhelds

A native runtime that loads the US PS Vita version of *Odin Sphere
Leifthrasir* (PCSE00899 v01.00) on ARM Linux handhelds. The game
runs as ARMv7 code. OSRT maps its relocatable modules and adapts Vita
system calls to the dcrt GLES renderer, SDL2, and native Linux services.

**Bring your own decrypted copy of the game.** This repository contains
the runtime source and build instructions.

> **Performance work is ongoing.** The R36S on dArkOS is the main
> optimization target.

## Installing with PortMaster

> **Unofficial PortMaster-compatible port.** OSRT is an independent project
> distributed through [GitHub Releases](https://github.com/AeolusUX/odinsphere-r36s/releases).
> It uses PortMaster’s launcher conventions (`control.txt`) and controller mappings
> so you can start it from the Ports menu. Report OSRT bugs on the
> [OSRT issue tracker](https://github.com/AeolusUX/odinsphere-r36s/issues).

### What you need

- An **ARM Linux handheld** with an ARM hard-float userland and
  firmware-provided EGL/GLES libraries. The setup below uses an
  R36S running dArkOS with PortMaster installed.
- Your own **decrypted US copy** of *Odin Sphere Leifthrasir*
  (**PCSE00899**, v01.00).
- The `odinsphere.zip` package. To build one, see the
  [PortMaster packaging guide](packaging/README.md).

### Preparing your game files

Keep the decrypted `eboot.bin`, five modules in `sce_module/`, and
the game's archives and other files together in their original layout.
The executable and modules can be decrypted SELF files or plain ELF
files; both load the same way.
The runtime uses the directory containing `eboot.bin` as the read-only
Vita `app0:` mount. Set `OSRT_APP0` if you keep the game data elsewhere.

### Steps

1. **Install `odinsphere.zip`.** Put it in your PortMaster `autoinstall`
   folder, then open PortMaster from the handheld's frontend.
2. **Copy the game files.** Put the contents of your US game folder
   directly inside `ports/odinsphere/gamedata/` on the card that holds
   your ports.

   ~~~text
   ports/
     Odin Sphere Leifthrasir.sh
     odinsphere/
       osrt-audit
       gamedata/
         eboot.bin
         Odin2_BT_US.CPK
         Odin2_OR_US.CPK
         Odin2_RE_US.CPK
         sce_module/
         sce_sys/
         ...other files from your game copy
   ~~~

3. **Launch Odin Sphere Leifthrasir** from Ports. Refresh the games list
   if the new entry is missing.

### Playing

- If the startup notice says **“There is no save data,”** press the
  right face button to continue.
- **Quit with Select + Start.** Builds with persistent saves store game
  progress in `ports/odinsphere/save/`. The published `v0.1.0-pre` still
  uses session-only saves.
- Controls and `settings.txt` options are listed in the
  [port notes](packaging/odinsphere/README.md).

### Save backups

Before the game overwrites its save, OSRT copies the previous one into
`ports/odinsphere/save-backups/auto-<date>-<time>/` (at most one every two
minutes; the last 10 are kept). Hold **Select + L1 + R1** for a second to
make a `manual-` backup at any time.

To restore a backup, or import a save from elsewhere, copy the backup folder
(or any folder holding `OS2SAVEFILE00.DAT`) into
`ports/odinsphere/save-import/` and launch the game. OSRT backs up the
current save as `before-import-…`, loads the imported one, and moves the
imported file to `save-backups/imported-…` so it is only imported once.

### Updating

Install the new `odinsphere.zip` over the old one. Keep `gamedata/`,
`save/`, `save-backups/` and `settings.txt`; the launcher and runtime files
are replaced.
- The shader cache can be reused on subsequent launches. Leave the
  game data and generated caches outside the source checkout.

### If something goes wrong

- **"Game files not decrypted".** The launcher checks `eboot.bin` and the
  five modules before starting. An encrypted file, or one copied straight
  from the Vita, stops the launch with this message; `log.txt` names the
  file. Decrypt your own copy of the game and copy it in again.
- **Black screen.** Check `ports/odinsphere/log.txt` for the SDL driver, Mali
  GLES context, and any shader compilation or linking errors. On the
  R36S, SDL needs access to the firmware's display and ARM Mali libraries.
- **No audio.** Set `DCRT_AUDIO_STATS=1` and inspect the SDL device and
  PCM queue lines. The R36S test used `AUDIODEV=plughw:0,0`.
  The AIS used `AUDIODEV=default` to share its ALSA mixer.
- **Texture seams.** Use `DCRT_RES_SCALE=0.55` or higher.
- **Older firmware** (glibc older than 2.38, or a missing `CXXABI_1.3.15`).
  The package carries `osrt-audit-glibc2.28`, which the launcher uses when
  the normal runtime cannot start. `log.txt` names the binary it picked.

## Status

The US release is playable through the opening and into **Valkyrie
Prelude Act 2** on the AIS (RK3562, Mali-G52), with controller input
and audio. On the R36S, the title intro, opening room, and Valkyrie
prologue run with input and audio. Full-game coverage is still being
tested, and R36S performance tuning is ongoing.

- [x] Loader: maps `eboot.bin` and the five supplied modules, applies
      Vita relocations, and binds cross-module imports.
- [x] Graphics: translated GXP shaders on GLES, batched draws, and
      aspect-preserving presentation.
- [x] Sound: dcrt's NGS mixer with LibAtrac9 and SDL output.
- [x] Input: controller navigation through the title, opening room,
      and Valkyrie entry.
- [ ] Wider PortMaster compatibility testing.
- [ ] Sustained 30 FPS in heavy Valkyrie scenes on the R36S.

### About the frame rate

At **0.55 render scale**, the internal display surface is about **528×299**
and is letterboxed on the R36S. The Griselda battlefield dialogue
averaged **19–20 FPS** on the R36S and about **27 FPS** on the AIS with
stock performance clocks. A later Valkyrie Act 2 sample on the AIS
averaged about **20 FPS**.

On the R36S, the earlier ETC2 trial reduced logged BC uploads taking
at least 4 ms from **31 to 3** through frame 4800. The dialogue averaged
**19.35 FPS** with the cache and **19.33 FPS** without it.

The PortMaster launcher builds a texture cache from the game archives
before the first launch (`osrt-etc2-build --from-game <gamedata> <cache>`,
using etcpak), and can add to it after the first clean exit. OSRT collects a limited sample while you play and shows a notice
while the encoder runs. Later launches use finished entries and decode
textures normally on a cache miss. The standalone runtime can still read
a prepared cache through `DCRT_ETC2_CACHE`.

## Build

Clone with the pinned submodules. From the OSRT workspace in PowerShell:

~~~powershell
git -c core.longpaths=true clone --recurse-submodules https://github.com/AeolusUX/odinsphere-r36s.git
cd odinsphere-r36s
docker build -t osrt-armhf-renderer:dev docker/armhf
docker run --rm -v "${PWD}:/src" -w /src osrt-armhf-renderer:dev sh -c 'set -eu; mkdir -p build-armhf/dcrt; cd build-armhf/dcrt; cmake /src -DCMAKE_TOOLCHAIN_FILE=/src/cmake/armhf-toolchain.cmake -DCMAKE_BUILD_TYPE=Release; cmake --build . --target osrt-audit -j4'
~~~

The resulting binary is `build-armhf/dcrt/osrt-audit`. CMake builds
Release by default, and the binary prints its git commit as
`[osrt] build …` at startup.

The package also carries `osrt-audit-glibc2.28` and
`osrt-etc2-build-glibc2.28`, the same programs linked against glibc 2.28
with a static C++ runtime, for older firmware. They are built with zig's
clang, adapted from dcrt:

~~~sh
python3 -m venv zigenv && zigenv/bin/pip install ziglang==0.14.1
ZIG="$PWD/zigenv/bin/python -m ziglang" ETC2=1 sh tools/build-glibc228.sh build-glibc228
~~~

The script stops if a binary needs anything newer than `GLIBC_2.28` or
links `libstdc++`. The [CI workflow](.github/workflows/build.yml) runs both
builds on each push to `main` and keeps the binaries for three days.

## Tests

The ARM Docker build has been smoke-tested with `qemu-arm`.
`tests/save_backup_test.c` checks the save folder, backups and import on the
host:

~~~sh
gcc -Iinclude -o save_backup_test tests/save_backup_test.c src/io.c
mkdir -p /tmp/osrt-save-test && ./save_backup_test /tmp/osrt-save-test
~~~
 For a local
offscreen renderer test, use SDL's `offscreen` video driver and Mesa
`GALLIUM_DRIVER=softpipe`. Set `OSRT_RENDERER=software` to run the CPU
diagnostic backend.

For a first-frame hardware check, run the following in the isolated
dArkOS display environment and inspect `first-frame.log` for the first
draws and display submissions.

~~~sh
cd /path/to/ports/odinsphere/gamedata
timeout -k 3 60 env SDL_VIDEO_EGL_DRIVER=libEGL.so \
  OSRT_RENDERER=dcrt DCRT_BATCH=0 DCRT_SHADER_CACHE=0 \
  DCRT_RING=unsync DCRT_RES_SCALE=1 \
  DCRT_TRACE_GXM=1 DCRT_TRACE_DRAWS=30 OSRT_GXM_TRACE=1 \
  DCRT_EGL_CHECK=1 ../osrt-audit --boot-trace eboot.bin \
  sce_module/libc.suprx sce_module/libface.suprx sce_module/libfios2.suprx \
  sce_module/libsmart.suprx sce_module/libult.suprx > first-frame.log 2>&1
~~~

## Design notes

- **Loader.** OSRT handles Odin's relocatable `0xFE04` executable and
  modules. The boot trace reports unresolved imports and startup faults.
- **Renderer.** dcrt provides GXP translation, GLES rendering, shader
  caching, and SDL presentation. OSRT adapts surface views and frame
  pacing for Odin.
- **Audio.** The dcrt backend uses the NGS mixer and ATRAC9 decoding.
  `OSRT_AUDIO=silent` selects the timing-only diagnostic path.

## Roadmap

1. Continue optimizing the R36S renderer and frame pacing toward
   sustained 30 FPS in heavy Valkyrie scenes.
2. Validate persistent saves and expand package testing.
3. Extend gameplay and device coverage.

## Related tools

- [Dragon's Crown dcrt](https://github.com/AeolusUX/dragonscrown-r36s)
- [Vita3K](https://github.com/Vita3K/Vita3K)
- [Vita toolchain SCE ELF specification](https://raw.githubusercontent.com/vitasdk/vita-toolchain/master/doc/specifications.pdf)

## AI assistance

This port was developed with the help of Codex, OpenAI's coding agent. I review the changes and test them on my own hardware. Bug reports are welcome, as for any other project.

## Credits

Development and on-device testing assisted by
[sbc-handheld-development-skill](https://github.com/Producdevity/sbc-handheld-development-skill)
by Producdevity.

## License

GPL-3.0-or-later. See [LICENSE](LICENSE). The dcrt snapshot and its
dependency notices are under [reference-dcrt/](reference-dcrt/).
