#!/bin/sh
# Builds the installable NSP for the Switch 1 port from the NRO build's NSO + NPDM + NACP and the icon.
#
#   tools/switch/make_nsp.sh
#
# The NSP contains the application (exefs: main + main.npdm) and its control data (control.nacp + icon). The game
# files are NOT inside it: they stay on the SD card at sdmc:/switch/fo3/ (Fallout3.exe, Data/, Fallout_default.ini,
# High.ini, ...), which is what the port reads. Installing the NSP puts Fallout 3 on the home menu; launching it runs
# the recompiled game with the SD card data.
#
# Needs hacBrewPack (https://github.com/rlaphoenix/hacBrewPack, GPL-2.0) and the console's prod.keys (the default is
# ~/.switch/prod.keys). hacBrewPack is built by tools/switch/build_hacbrewpack.sh.
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
GDIR=$ROOT/port/switch/fo3
BUILD=$GDIR/build
TITLEID=0100000000ff3000
HACBREWPACK=${HACBREWPACK:-$ROOT/local/tools/hacbrewpack/hacbrewpack}
KEYS=${KEYS:-/home/joseti/projects/f3-switch/fo3Ounce/local/keys_hbp3}
OUT=$ROOT/dist
STAGE=$ROOT/local/nsp/fo3

[ -f "$GDIR/fo3.nro" ] || { echo "missing $GDIR/fo3.nro: run tools/switch/build.sh port/switch/fo3 first" >&2; exit 1; }
[ -f "$GDIR/fo3.nso" ] || { echo "missing $GDIR/fo3.nso: run tools/switch/build.sh port/switch/fo3 make fo3.nso first" >&2; exit 1; }
[ -f "$GDIR/fo3.npdm" ] || { echo "missing $GDIR/fo3.npdm" >&2; exit 1; }
[ -f "$GDIR/fo3.nacp" ] || { echo "missing $GDIR/fo3.nacp" >&2; exit 1; }
[ -x "$HACBREWPACK" ] || { echo "missing hacBrewPack at $HACBREWPACK: run tools/switch/build_hacbrewpack.sh" >&2; exit 1; }
[ -f "$KEYS" ] || { echo "missing keyset $KEYS" >&2; exit 1; }

rm -rf "$STAGE"
mkdir -p "$STAGE/exefs" "$STAGE/control" "$OUT"
cp "$GDIR/fo3.nso" "$STAGE/exefs/main"
cp "$GDIR/fo3.npdm" "$STAGE/exefs/main.npdm"
cp "$GDIR/fo3.nacp" "$STAGE/control/control.nacp"
cp "$GDIR/icon.jpg" "$STAGE/control/icon_AmericanEnglish.dat"

# --nologo: no Nintendo logo/startup movie (they are not ours to ship); the system shows a black screen while loading.
"$HACBREWPACK" -k "$KEYS" --titleid "0x$TITLEID" --keygeneration 1 --nologo --noromfs \
    --exefsdir "$STAGE/exefs" --controldir "$STAGE/control" \
    --nspdir "$OUT" --tempdir "$ROOT/local/nsp/temp" --ncadir "$ROOT/local/nsp/nca"

NSP=$OUT/$TITLEID.nsp
[ -f "$NSP" ] || { echo "hacBrewPack did not produce $NSP" >&2; exit 1; }
mv "$NSP" "$OUT/fo3.nsp"
ls -lh "$OUT/fo3.nsp"
