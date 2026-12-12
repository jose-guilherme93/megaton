#!/bin/sh
# Stages the game files on the SD card for the Switch 1 port (the NSP itself is not enough: the game reads its data
# folder, sdmc:/switch/fo3/).
#
#   sh tools/switch/stage_sd.sh <target>            # target = the folder to become /switch/fo3 (e.g. /mnt/sd/switch/fo3)
#
# Copies the validated 1.7.0.3 patched Fallout3.exe (../Fallout3_1703.exe), Fallout_default.ini and the preset INIs
# from the Steam GOTY copy, and the whole Data/ folder; the NRO goes next to them.
set -eu
SRC="${SRC:-/home/joseti/.local/share/Steam/steamapps/common/Fallout 3 goty}"
DST=${1:?usage: tools/switch/stage_sd.sh <target>}
DST=${DST%/}
[ -d "$DST" ] || { mkdir -p "$DST"; exit 0; }
cp /home/joseti/projects/f3-switch/Fallout3_1703.exe "$DST/Fallout3.exe"
cp "$SRC/Fallout_default.ini" "$DST/Fallout_default.ini"
cp "$SRC/high.ini" "$DST/High.ini"
cp "$SRC/low.ini" "$DST/Low.ini"
cp "$SRC/medium.ini" "$DST/Medium.ini"
cp "$SRC/VeryHigh.ini" "$DST/VeryHigh.ini"
cp -R "$SRC/Data" "$DST/Data"
cp /home/joseti/projects/f3-switch/fo3Ounce/port/switch/fo3/fo3.nro "$DST/fo3.nro"
echo "staged Fallout 3 into $DST"
