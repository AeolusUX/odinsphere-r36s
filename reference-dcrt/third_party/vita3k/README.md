# Vita3K subset

Files copied from the Vita3K emulator (https://github.com/Vita3K/Vita3K),
GPL-2.0-or-later, at commit 6f8e4e23799bd6200b4ffe9076e8db92862f14b3
(2026-11-27). Copyright the Vita3K team; see `licenses/Vita3K-GPL-2.txt`.
Every copied source file carries the "version 2 or (at your option) any
later version" notice (apart from `astc_formats.inc`, a 14-line list of
block sizes), so dcrt uses them under GPL-3.0-or-later.

Included: `vita3k/shader` (GXP/USSE to SPIR-V/GLSL recompiler, without
its CMakeLists.txt),
`vita3k/gxm` (types, functions, gxp.cpp, color.cpp, textures.cpp,
attributes.cpp, stream.cpp), `vita3k/features/include/features/state.h`, a
few headers from `vita3k/util/include/util`, and the texture decoders
`vita3k/renderer/src/texture/{format.cpp,pvrt-dec.cpp,astc_formats.inc}`
with `renderer/include/renderer/pvrt-dec.h` (the PVRTC decoder is
Imagination Technologies' MIT-licensed code, as in Vita3K).

dcrt's own GXM renderer (`src/gxm/`) is written after Vita3K's SceGxm
module and OpenGL renderer; the files there say which parts follow which
Vita3K source.

## Changes made for dcrt

- `shader/src/spirv_recompiler.cpp`: the `#ifdef __ANDROID__` blocks also
  apply when `DCRT_GLES` is defined, so shaders are generated for OpenGL ES;
  the GLSL ES version comes from `DCRT_GLSL_ES_VERSION` (default 310)
  instead of a fixed 320.
- Vita3K's `util/log.h`, `util/fs.h` and `renderer/functions.h` are
  replaced by small stand-ins in `src/vita3k_shim/` (fmt only, no spdlog or
  boost; only the texture helpers are declared).
- `shader/uniform_block.h` has no licence notice in Vita3K, so it is not
  copied: `src/vita3k_shim/shader/uniform_block.h` is dcrt's own version
  with the same buffer layout.

Nothing else is modified.
