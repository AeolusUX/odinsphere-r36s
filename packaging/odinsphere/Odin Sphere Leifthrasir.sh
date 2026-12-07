#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later

XDG_DATA_HOME=${XDG_DATA_HOME:-$HOME/.local/share}
if [ -d /opt/system/Tools/PortMaster ]; then
  controlfolder=/opt/system/Tools/PortMaster
elif [ -d /opt/tools/PortMaster ]; then
  controlfolder=/opt/tools/PortMaster
elif [ -d "$XDG_DATA_HOME/PortMaster" ]; then
  controlfolder="$XDG_DATA_HOME/PortMaster"
else
  controlfolder=/roms/ports/PortMaster
fi

source "$controlfolder/control.txt"
export PORT_32BIT="Y"
[ -f "$controlfolder/mod_${CFW_NAME}.txt" ] && source "$controlfolder/mod_${CFW_NAME}.txt"
get_controls

GAMEDIR=/$directory/ports/odinsphere
cd "$GAMEDIR" || { pm_finish; exit 1; }
exec > >(tee "$GAMEDIR/log.txt") 2>&1

# Log header for bug reports; OSRT adds its build and settings lines.
echo "=== Odin Sphere Leifthrasir port log, $(date '+%Y-%m-%d %H:%M:%S') ==="
echo "device: ${DEVICE_NAME:-?}, CFW: ${CFW_NAME:-?} ${CFW_VERSION:-}, screen: ${DISPLAY_WIDTH:-?}x${DISPLAY_HEIGHT:-?}"

modules=(gamedata/sce_module/{libc,libface,libfios2,libsmart,libult}.suprx)
for file in gamedata/eboot.bin gamedata/Odin2_{BT,OR,RE}_US.CPK "${modules[@]}"; do
  if [ ! -r "$file" ]; then
    pm_show_error "Missing $file. Copy your own decrypted US PS Vita game (PCSE00899) into ports/odinsphere/gamedata." --title "Game files missing" --type warning
    pm_finish
    exit 1
  fi
done

# Use the glibc 2.28 build (static C++ runtime) when the normal one cannot
# start on this firmware: then it does not even print its usage line.
$ESUDO chmod +x "$GAMEDIR/osrt-audit" "$GAMEDIR/osrt-audit-glibc2.28" 2>/dev/null
BINARY=osrt-audit
ENCODER=osrt-etc2-build
if ! "$GAMEDIR/osrt-audit" 2>&1 | grep -q '^usage:' && [ -x "$GAMEDIR/osrt-audit-glibc2.28" ]; then
  BINARY=osrt-audit-glibc2.28
  ENCODER=osrt-etc2-build-glibc2.28
fi
echo "binary: $BINARY"

# muOS on PowerVR devices (A133P) has no 32-bit GPU driver, and its 32-bit
# GL forwarder (mugl) offers only OpenGL ES 2.0. Draw through dcgl instead:
# a 64-bit helper that runs the renderer's OpenGL ES 3.1 calls on the 64-bit
# driver. DCRT_DCGL=1 forces it, DCRT_DCGL=0 turns it off.
$ESUDO chmod +x "$GAMEDIR/dcgl/dcgl-server" 2>/dev/null
if [ -x "$GAMEDIR/dcgl/dcgl-server" ] && [ "${DCRT_DCGL:-auto}" != 0 ] &&
   { [ "${DCRT_DCGL:-auto}" = 1 ] || grep -q mugl /usr/lib32/libGLESv2.so.2 2>/dev/null; }; then
  export LD_LIBRARY_PATH="$GAMEDIR/dcgl${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" DCRT_GL_FORWARDER=1
  # dcgl gives each glBufferData fresh storage, so the default buffer pool
  # (draws bound before their data is uploaded) draws nothing; use the
  # mapped rings, as Dragon's Crown does.
  export DCRT_RING="${DCRT_RING:-unsync}"
  echo "graphics: dcgl (64-bit GL helper)"
fi

export SDL_GAMECONTROLLERCONFIG="$sdl_controllerconfig"
export OSRT_SAVE_DIR="${OSRT_SAVE_DIR:-$GAMEDIR/save}"
# The render scale comes from settings.txt (performance=1, the default,
# draws at 0.55); DCRT_RES_SCALE set before launch still wins.
export DCRT_SHADER_CACHE="$GAMEDIR/shadercache"

# Adapted from dcrt's first-exit texture preparation. The game records
# sources during play and the separate encoder runs after a clean exit.
cache="$GAMEDIR/texturecache"
capture="$cache/capture"
encoder="$GAMEDIR/$ENCODER"
prepare_cache=0
if [ "${DCRT_ETC2_AUTO:-1}" != 0 ] && [ -z "${DCRT_ETC2_CACHE:-}" ] &&
   [ -z "${DCRT_ETC2_CAPTURE:-}" ]; then
  # Before the first launch, build the cache straight from the game's
  # archives (about a minute on the R36S). Textures the game makes at run
  # time are still captured during play and encoded after a clean exit.
  if [ ! -f "$cache/.prebuild-v1" ] && [ -f "$encoder" ]; then
    $ESUDO chmod +x "$encoder" 2>/dev/null
    if [ -x "$encoder" ] && mkdir -p "$cache"; then
      echo "Building texture cache from the game files..."
      prebuild=("$encoder" --from-game gamedata "$cache")
      if command -v timeout >/dev/null 2>&1; then
        prebuild=(timeout 900 "${prebuild[@]}")
      fi
      if (
        "./$BINARY" --cache-progress &
        notice_pid=$!
        trap 'kill -KILL "$notice_pid" 2>/dev/null; wait "$notice_pid" 2>/dev/null' EXIT
        "${prebuild[@]}" | grep -v '^progress '
        exit "${PIPESTATUS[0]}"
      ); then
        touch "$cache/.prebuild-v1"
      else
        rm -f -- "$cache/"*.etc2.tmp.??????
        echo "Texture cache build stopped. It continues on the next launch."
      fi
    fi
  fi
  if compgen -G "$cache/*.etc2" >/dev/null; then
    export DCRT_ETC2_CACHE="$cache"
  fi
  if [ ! -f "$cache/.initial-build-v1" ] && [ -f "$encoder" ]; then
    $ESUDO chmod +x "$encoder" 2>/dev/null
    if [ -x "$encoder" ] && mkdir -p "$capture"; then
      prepare_cache=1
      if ! compgen -G "$capture/*.rgba" >/dev/null; then
        export DCRT_ETC2_CAPTURE="$capture"
        export DCRT_ETC2_CAPTURE_AUTO=1
      fi
    fi
  fi
fi

pm_platform_helper "$GAMEDIR/$BINARY"
"./$BINARY" --run gamedata/eboot.bin
game_status=$?
echo "=== $BINARY exited with code $game_status ==="

# 3 and 4 come from the file check before loading; log.txt names the file.
if [ "$game_status" = 3 ] || [ "$game_status" = 4 ]; then
  if [ "$game_status" = 3 ]; then
    reason="Your game files are still encrypted."
  else
    reason="A game file is not a decrypted PS Vita program (it may still be encrypted, or damaged)."
  fi
  pm_show_error "$reason Decrypt your own US copy of the game (PCSE00899) and copy it into ports/odinsphere/gamedata. log.txt names the file." --title "Game files not decrypted" --type warning
  pm_finish
  exit 1
fi

if [ "$prepare_cache" = 1 ] && [ "$game_status" = 0 ]; then
  rm -f -- "$capture/"*.rgba.tmp.?????? "$cache/"*.etc2.tmp.??????
  if compgen -G "$capture/*.rgba" >/dev/null; then
    echo "Building texture cache for the next launch..."
    encode=("$encoder" "$capture" "$cache" --consume)
    if command -v timeout >/dev/null 2>&1; then
      encode=(timeout 120 "${encode[@]}")
    fi
    if (
      "./$BINARY" --cache-progress &
      notice_pid=$!
      trap 'kill -KILL "$notice_pid" 2>/dev/null; wait "$notice_pid" 2>/dev/null' EXIT
      "${encode[@]}"
    ); then
      touch "$cache/.initial-build-v1"
      rmdir "$capture" 2>/dev/null
    else
      echo "Texture preparation stopped. Completed entries will be used on the next launch."
    fi
  fi
fi
pm_finish
