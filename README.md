<p align="center">
  <img src="docs/logo.png" alt="OCRT Runtime logo" width="600">
</p>

# OSRT: Odin Sphere Runtime

An exploratory standalone runtime for the US PS Vita retail release of *Odin Sphere Leifthrasir* (`PCSE00899`) on an R36S running dArkOS. OSRT combines its multi-module Vita loader with the owner's dcrt shader translator and GLES renderer.

OSRT uses the same GPL-3.0-or-later license as dcrt; see [LICENSE](LICENSE).

The ARM hard-float diagnostic maps Odin's executable and five decrypted modules on the R36S. The boot trace initializes libc, starts Odin and its worker threads, and reports the first unsupported call or fault. It uses the directory containing `eboot.bin` as the read-only `app0:` mount. Set `OSRT_APP0` to the directory of your decrypted game files if you stage the executable elsewhere. Keep the game files, saves, and keys outside the project.

On the R36S, the title intro renders through dcrt's Mali GLES backend and
has been seen on the physical LCD. The title prompt accepts controller
input, and New Game reaches the opening room where Cross picks up Socrates
and the D-pad moves Alice.
The startup runtime uses an optional session-only save. Persistent saves
remain pending.

On ARM builds with the dcrt backend, Odin's audio uses dcrt's NGS mixer,
LibAtrac9 decoder, and SDL audio output. Set `OSRT_AUDIO=silent` to use
OSRT's earlier timing-only audio path. Set `DCRT_AUDIO_STATS=1` to log the
PCM levels and queue stats for a hardware run.

The ARM build selects the dcrt GXM backend by default. Set `OSRT_RENDERER=software`
to run the earlier CPU diagnostic. dcrt creates the GLES context through SDL2.
Offscreen testing can use SDL's `offscreen` video driver and Mesa. Run a physical
display test through the dArkOS launch environment so SDL has access to the screen.
For local ARM QEMU tests, the verified Mesa driver is `GALLIUM_DRIVER=softpipe`.

## Checkout

Clone with submodules.

    git -c core.longpaths=true clone --recurse-submodules https://github.com/AeolusUX/odinsphere-r36s.git

Replace R36S_HOST with your device address. Stage your own decrypted US game files in /roms/osrt-test before the hardware checks.

## First-frame hardware check

From the OSRT workspace in PowerShell, build and upload to the existing test
directory on the R36S.

```powershell
docker build -t osrt-armhf-renderer:dev docker/armhf
docker run --rm -v "${PWD}:/src" -w /src osrt-armhf-renderer:dev sh -c 'set -eu; mkdir -p build-armhf/dcrt; cd build-armhf/dcrt; cmake /src -DCMAKE_TOOLCHAIN_FILE=/src/cmake/armhf-toolchain.cmake -DCMAKE_BUILD_TYPE=Release; cmake --build . --target osrt-audit -j4'
scp build-armhf/dcrt/osrt-audit ark@R36S_HOST:/roms/osrt-test/osrt-audit
```

Run the following from the dArkOS launch environment that gives the working
dcrt port display access. Use the firmware's SDL backend and its 32-bit Mali
library paths. The SDL `offscreen` driver is for local Mesa checks.

```sh
cd /roms/osrt-test
ulimit -c 0
timeout -k 3 60 env SDL_VIDEO_EGL_DRIVER=libEGL.so \
  OSRT_RENDERER=dcrt DCRT_BATCH=0 DCRT_SHADER_CACHE=0 \
  DCRT_RING=unsync DCRT_RES_SCALE=1 \
  DCRT_TRACE_GXM=1 DCRT_TRACE_DRAWS=30 OSRT_GXM_TRACE=1 \
  DCRT_EGL_CHECK=1 ./osrt-audit --boot-trace eboot.bin \
  sce_module/libc.suprx sce_module/libface.suprx sce_module/libfios2.suprx \
  sce_module/libsmart.suprx sce_module/libult.suprx > first-frame.log 2>&1
grep -E 'video:|draw prim|OSRT display frame|shader did not compile|program did not link|could not be translated|startup fault|unresolved function' first-frame.log
```

Capture the SDL driver and GLES context lines, draws with `err 0`, and
`OSRT display frame` lines. A GPU surface in the log verifies submission.
Confirm the first visible image on the LCD separately.

## R36S performance run

Use dcrt batching and a 0.55 render scale for the R36S performance
profile. This renders at 528×299 with letterboxing. Lower render scales
showed visible texture seams on the R36S. For a sharper 640×363 render,
set `DCRT_RES_SCALE=0.667`.
The renderer selects dcrt's unsynchronized upload rings automatically on Mali.
The shader cache reuses translated shaders and driver program binaries across runs.

```sh
cd /roms/osrt-test
timeout -s INT -k 4 40 env SDL_VIDEO_EGL_DRIVER=libEGL.so AUDIODEV=plughw:0,0 \
  OSRT_SESSION_SAVE=1 DCRT_BATCH=1 DCRT_RES_SCALE=0.55 \
  DCRT_SHADER_CACHE="$PWD/osrt-shadercache" \
  ./osrt-audit --boot-trace eboot.bin \
  sce_module/libc.suprx sce_module/libface.suprx sce_module/libfios2.suprx \
  sce_module/libsmart.suprx sce_module/libult.suprx > performance.log 2>&1
grep -E 'Mali buffer|shader cache|perf (summary|fps|per frame)' performance.log
```

Press a face button once the startup prompt is visible. The cache directory
contains generated renderer data and can be reused for subsequent runs.

## Prototype status

The R36S runs the opening room and the Valkyrie prologue with controller input and audio. The Griselda checkpoint averages about 19–20 FPS at 0.55 render scale. The AIS comparison reached about 27 FPS in that scene. Sustained 30 FPS on the R36S and persistent saves remain open.

The optional offline ETC2 cache reduced first-use texture upload stalls in the test run.

## References

- dcrt supplies the GXP translator, shader cache, GXM rendering, and SDL presentation. [Dragon's Crown dcrt](https://github.com/AeolusUX/dragonscrown-r36s)
- Muramasa Rebirth Vita port at `the supplied Muramasa Rebirth checkout` is a GPLv3 reference available for reuse.
- Upstream Vita3K provides behavior and format documentation. dcrt's converter builds with the existing dependencies in its checkout. [Vita3K](https://github.com/Vita3K/Vita3K)
- [Vita toolchain SCE ELF specification](https://raw.githubusercontent.com/vitasdk/vita-toolchain/master/doc/specifications.pdf) - public format reference
- [Vita3K compatibility list](https://vita3k.org/compatibility?lang=eng)
- [Vita3K Quickstart](https://vita3k.org/quickstart)

The dcrt checkout retains its license and dependency notices under `reference-dcrt/`. OSRT builds those sources in place. The Muramasa copy currently available locally contains an ARMv7 runtime binary and build metadata.
