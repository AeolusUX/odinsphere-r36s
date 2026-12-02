<p align="center">
  <img src="docs/logo.png" alt="OCRT Runtime logo" width="600">
</p>

# OSRT: Odin Sphere Leifthrasir Vita runtime for Linux handhelds

A native runtime that loads the US PS Vita version of *Odin Sphere
Leifthrasir* (PCSE00899 v01.00) on ARM Linux handhelds. The game
runs as ARMv7 code. OSRT maps its relocatable modules and adapts Vita
system calls to the dcrt GLES renderer, SDL2, and native Linux services.

**Bring your own decrypted copy of the game.** This repository contains
the runtime source and build instructions.

> **Performance work is ongoing.** The R36S on dArkOS is the main
> optimization target. The launch below uses session-only saves.

## Installing from source

### What you need

- An **ARM Linux handheld** with an ARM hard-float userland and
  firmware-provided EGL/GLES libraries. The setup below uses an
  R36S running dArkOS.
- Your own **decrypted US copy** of *Odin Sphere Leifthrasir*
  (**PCSE00899**, v01.00).
- A computer with **Git and Docker** to build the runtime, and SSH or
  another way to copy files to the handheld.

### Preparing your game files

Keep the decrypted `eboot.bin`, five modules in `sce_module/`, and
the game's archives and other files together in their original layout.
The runtime uses the directory containing `eboot.bin` as the read-only
Vita `app0:` mount. Set `OSRT_APP0` if you keep the game data elsewhere.

### Steps

1. **Build the runtime** using the commands under [Build](#build).
2. **Stage the game** on the R36S. The examples use `/roms/osrt-test`.
   Put the files from inside the US game folder directly in that
   directory.

   ~~~text
   /roms/osrt-test/
     eboot.bin
     Odin2_BT_US.CPK
     Odin2_OR_US.CPK
     Odin2_RE_US.CPK
     sce_module/
       libc.suprx
       libface.suprx
       libfios2.suprx
       libsmart.suprx
       libult.suprx
     sce_sys/
     ...other files from your game copy
   ~~~

3. **Copy the runtime** into the same staging directory. Replace
   `R36S_HOST` with your device address.

   ~~~sh
   scp build-armhf/dcrt/osrt-audit ark@R36S_HOST:/roms/osrt-test/osrt-audit
   ~~~

4. **Launch from the dArkOS display environment.** For an isolated SSH
   test, suspend EmulationStation first so SDL can open the display,
   and restore it after the runtime exits.

   ~~~sh
   cd /roms/osrt-test
   chmod +x osrt-audit
   ulimit -c 0
   env SDL_VIDEO_EGL_DRIVER=libEGL.so AUDIODEV=plughw:0,0 \
     OSRT_SESSION_SAVE=1 DCRT_BATCH=1 DCRT_RES_SCALE=0.55 \
     DCRT_SHADER_CACHE="$PWD/osrt-shadercache" \
     ./osrt-audit --boot-trace eboot.bin \
     sce_module/libc.suprx sce_module/libface.suprx sce_module/libfios2.suprx \
     sce_module/libsmart.suprx sce_module/libult.suprx > performance.log 2>&1
   ~~~

### Playing

- If the startup notice says **“There is no save data,”** press the
  right face button to continue.
- **Quit with Select + Start.** Progress from this session-only launch
  is discarded at exit.
- The shader cache can be reused on subsequent launches. Leave the
  game data and generated caches outside the source checkout.

### If something goes wrong

- **Black screen.** Check `performance.log` for the SDL driver, Mali
  GLES context, and any shader compilation or linking errors. On the
  R36S, SDL needs access to the firmware's display and ARM Mali libraries.
- **No audio.** Set `DCRT_AUDIO_STATS=1` and inspect the SDL device and
  PCM queue lines. The R36S test used `AUDIODEV=plughw:0,0`.
  The AIS used `AUDIODEV=default` to share its ALSA mixer.
- **Texture seams.** Use `DCRT_RES_SCALE=0.55` or higher.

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
- [ ] Persistent saves and a Ports-menu package.
- [ ] Sustained 30 FPS in heavy Valkyrie scenes on the R36S.

### About the frame rate

At **0.55 render scale**, the internal display surface is about **528×299**
and is letterboxed on the R36S. The Griselda battlefield dialogue
averaged **19–20 FPS** on the R36S and about **27 FPS** on the AIS with
stock performance clocks. A later Valkyrie Act 2 sample on the AIS
averaged about **20 FPS**.

On the R36S, the opt-in ETC2 cache reduced logged BC uploads taking
at least 4 ms from **31 to 3** through frame 4800. The dialogue averaged
**19.35 FPS** with the cache and **19.33 FPS** without it. The runtime
reads a prepared cache through `DCRT_ETC2_CACHE` and falls back to its
usual texture path for missing entries. The offline encoder adapter
is in `tools/osrt-etc2-build.cpp`.

## Build

Clone with the pinned submodules. From the OSRT workspace in PowerShell:

~~~powershell
git -c core.longpaths=true clone --recurse-submodules https://github.com/AeolusUX/odinsphere-r36s.git
cd odinsphere-r36s
docker build -t osrt-armhf-renderer:dev docker/armhf
docker run --rm -v "${PWD}:/src" -w /src osrt-armhf-renderer:dev sh -c 'set -eu; mkdir -p build-armhf/dcrt; cd build-armhf/dcrt; cmake /src -DCMAKE_TOOLCHAIN_FILE=/src/cmake/armhf-toolchain.cmake -DCMAKE_BUILD_TYPE=Release; cmake --build . --target osrt-audit -j4'
~~~

The resulting binary is `build-armhf/dcrt/osrt-audit`.

## Tests

The ARM Docker build has been smoke-tested with `qemu-arm`. For a local
offscreen renderer test, use SDL's `offscreen` video driver and Mesa
`GALLIUM_DRIVER=softpipe`. Set `OSRT_RENDERER=software` to run the CPU
diagnostic backend.

For a first-frame hardware check, run the following in the isolated
dArkOS display environment and inspect `first-frame.log` for the first
draws and display submissions.

~~~sh
cd /roms/osrt-test
timeout -k 3 60 env SDL_VIDEO_EGL_DRIVER=libEGL.so \
  OSRT_RENDERER=dcrt DCRT_BATCH=0 DCRT_SHADER_CACHE=0 \
  DCRT_RING=unsync DCRT_RES_SCALE=1 \
  DCRT_TRACE_GXM=1 DCRT_TRACE_DRAWS=30 OSRT_GXM_TRACE=1 \
  DCRT_EGL_CHECK=1 ./osrt-audit --boot-trace eboot.bin \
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
2. Validate persistent saves and finish a Ports-menu package.
3. Extend gameplay and device coverage.

## Related tools

- [Dragon's Crown dcrt](https://github.com/AeolusUX/dragonscrown-r36s)
- [Vita3K](https://github.com/Vita3K/Vita3K)
- [Vita toolchain SCE ELF specification](https://raw.githubusercontent.com/vitasdk/vita-toolchain/master/doc/specifications.pdf)

## AI assistance

This port was developed with the help of Codex, OpenAI's coding agent. I review the changes and test them on my own hardware. Bug reports are welcome, as for any other project.

## License

GPL-3.0-or-later. See [LICENSE](LICENSE). The dcrt snapshot and its
dependency notices are under [reference-dcrt/](reference-dcrt/).
