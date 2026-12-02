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
export OSRT_SESSION_SAVE=1
export DCRT_RES_SCALE=0.55
export DCRT_SHADER_CACHE="$GAMEDIR/shadercache"
pm_platform_helper "$GAMEDIR/osrt-audit"
./osrt-audit --boot-trace gamedata/eboot.bin "${modules[@]}"
echo "OSRT exited with code $?"
pm_finish
