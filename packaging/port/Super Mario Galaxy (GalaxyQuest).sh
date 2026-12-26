#!/bin/bash

XDG_DATA_HOME=${XDG_DATA_HOME:-$HOME/.local/share}

if [ -d "/opt/system/Tools/PortMaster/" ]; then
  controlfolder="/opt/system/Tools/PortMaster"
elif [ -d "/opt/tools/PortMaster/" ]; then
  controlfolder="/opt/tools/PortMaster"
elif [ -d "$XDG_DATA_HOME/PortMaster/" ]; then
  controlfolder="$XDG_DATA_HOME/PortMaster"
else
  controlfolder="/roms/ports/PortMaster"
fi

source $controlfolder/control.txt
[ -f "${controlfolder}/mod_${CFW_NAME}.txt" ] && source "${controlfolder}/mod_${CFW_NAME}.txt"
get_controls

GAMEDIR=/$directory/ports/smgalaxy
BINARY=galaxy.${DEVICE_ARCH}

cd $GAMEDIR

> "$GAMEDIR/log.txt" && exec > >(tee "$GAMEDIR/log.txt") 2>&1

# The converted game is there. A converted archive starts with CRAR, one
# straight from the disc with Yaz0.
game_ready() {
  [ -f "$GAMEDIR/data/sys/fst.bin" ] && [ "$(head -c 4 "$GAMEDIR/data/files/ObjectData/Coin.arc" 2>/dev/null)" = "CRAR" ]
}

# First start: convert the player's disc image, from smgalaxy/disc or the Wii ROM folder.
if ! game_ready; then
  export GALAXY_DISC_DIRS="/$directory/wii"
  if ! command -v python3 > /dev/null || [ ! -f "$GAMEDIR/convert/galaxy-convert.${DEVICE_ARCH}.so" ]; then
    pm_show_error "Game files missing, and this device cannot convert them itself. Convert your disc on a PC as the README explains and copy the files and sys folders to ports/smgalaxy/data/." --type warning
    pm_finish
    exit 0
  fi
  # The files in the zip all have the same date, so Python must not keep compiled copies of an older version.
  problem=$(python3 -B -X pycache_prefix=/nonexistent "$GAMEDIR/convert/convert.py" --check "$GAMEDIR" "$GALAXY_DISC_DIRS" 2>&1)
  if [ $? != 0 ]; then
    echo "$problem"
    problem=$(sed -n 's/^ERROR: //p' <<< "$problem" | tail -n 1)
    pm_show_error "${problem:-The game cannot be converted. See smgalaxy/log.txt.}" --type warning
    pm_finish
    exit 0
  fi
  export PATCHER_FILE="$GAMEDIR/galaxy-prepare"
  export PATCHER_GAME="Super Mario Galaxy"
  export PATCHER_TIME="7 to 15 minutes"
  $ESUDO chmod +x "$PATCHER_FILE"
  if [ -f "$controlfolder/utils/patcher.txt" ]; then
    source "$controlfolder/utils/patcher.txt"
  else
    pm_message "Converting Super Mario Galaxy. This takes $PATCHER_TIME and happens only once."
    "$PATCHER_FILE" || pm_show_error "$(sed -n 's/^ERROR: //p' "$GAMEDIR/convert.log" | tail -n 1)" --type warning
  fi
  cd "$GAMEDIR"
  if ! game_ready; then
    pm_finish
    exit 0
  fi
fi

export SDL_GAMECONTROLLERCONFIG="$sdl_controllerconfig"
export GALAXY_DATA="$GAMEDIR/data"
export GALAXY_SAVE="$GAMEDIR/save"
export GALAXY_LOG="$GAMEDIR/galaxy.log"
# 30 pictures a second on screen; the game itself still runs at 60
export GALAXY_SWAP_INTERVAL=2
# Clock speeds are left alone, so heat is kept low in the game itself: loading
# rests on a warm device, and the picture gets smaller from 60 C on.
export GALAXY_COOLLOAD=1
export GALAXY_CORES=1
export GALAXY_AUTOSCALE=2
export GALAXY_AUTOSCALE_HEAT=2
export GALAXY_SIZE_HEAT=60
# At stock clocks a hot scene gains degrees quickly: fewer pictures from 65 C on.
export GALAXY_HEAT_HI=65

$ESUDO chmod +x "$GAMEDIR/$BINARY"

$GPTOKEYB2 "$BINARY" > /dev/null 2>&1 &

pm_platform_helper "$GAMEDIR/$BINARY"

./$BINARY

pm_finish
