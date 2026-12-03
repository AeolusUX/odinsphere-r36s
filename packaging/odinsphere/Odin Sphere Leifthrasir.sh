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
export PORT_32BIT=Y
[ -f "$controlfolder/mod_${CFW_NAME}.txt" ] && source "$controlfolder/mod_${CFW_NAME}.txt"
get_controls

GAMEDIR=/$directory/ports/odinsphere
cd "$GAMEDIR" || { pm_finish; exit 1; }
exec > >(tee "$GAMEDIR/log.txt") 2>&1

modules=(gamedata/sce_module/{libc,libface,libfios2,libsmart,libult}.suprx)
for file in gamedata/eboot.bin gamedata/Odin2_{BT,OR,RE}_US.CPK "${modules[@]}"; do
  if [ ! -r "$file" ]; then
    pm_show_error "Missing $file. Copy your own decrypted US PS Vita game (PCSE00899) into ports/odinsphere/gamedata." --title "Game files missing" --type warning
    pm_finish
    exit 1
  fi
done

$ESUDO chmod +x "$GAMEDIR/osrt-audit"
export SDL_GAMECONTROLLERCONFIG="$sdl_controllerconfig"
export OSRT_SAVE_DIR="${OSRT_SAVE_DIR:-$GAMEDIR/save}"
export DCRT_RES_SCALE=0.55
export DCRT_SHADER_CACHE="$GAMEDIR/shadercache"

# Adapted from dcrt's first-exit texture preparation. The game records
# sources during play and the separate encoder runs after a clean exit.
cache="$GAMEDIR/texturecache"
capture="$cache/capture"
encoder="$GAMEDIR/osrt-etc2-build"
prepare_cache=0
if [ "${DCRT_ETC2_AUTO:-1}" != 0 ] && [ -z "${DCRT_ETC2_CACHE:-}" ] &&
   [ -z "${DCRT_ETC2_CAPTURE:-}" ]; then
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

pm_platform_helper "$GAMEDIR/osrt-audit"
./osrt-audit --boot-trace gamedata/eboot.bin "${modules[@]}"
game_status=$?
echo "OSRT exited with code $game_status"

if [ "$prepare_cache" = 1 ] && [ "$game_status" = 0 ]; then
  rm -f -- "$capture/"*.rgba.tmp.?????? "$cache/"*.etc2.tmp.??????
  if compgen -G "$capture/*.rgba" >/dev/null; then
    echo "Building texture cache for the next launch..."
    encode=("$encoder" "$capture" "$cache" --consume)
    if command -v timeout >/dev/null 2>&1; then
      encode=(timeout 120 "${encode[@]}")
    fi
    if (
      ./osrt-audit --cache-progress &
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
