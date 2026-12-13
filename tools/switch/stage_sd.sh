#!/bin/sh
# Megaton setup: copies the Fallout 3 files YOU OWN (a Steam/GOG GOTY install, patched to 1.7.0.3) and the port's NRO
# into the folder the game reads on the SD card. Nothing of the game ships with Megaton: this is the step that puts your
# copy in place. After it, the NSP on the home menu starts the game with no further setup.
#
#   tools/switch/stage_sd.sh [game folder] [target]
#
# game folder: the Fallout 3 installation (the one with Fallout3.exe and Data/). Default: the Steam GOTY install.
# target:      where to copy to. A mounted SD card (e.g. /run/media/you/SD/switch/megaton) or an MTP location, which is
#              the default and needs DBI running on the console with its MTP responder on:
#                "mtp:/DBI MTP Responder/1: Cartão SD/switch/megaton"
#
# Environment: EXE=<patched Fallout3.exe>  NRO=<megaton.nro>  VERIFY=0 to skip the byte-for-byte read-back check.
set -eu

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
SRC=${1:-${SRC:-$HOME/.local/share/Steam/steamapps/common/Fallout 3 goty}}
DST=${2:-${DST:-mtp:/DBI MTP Responder/1: Cartão SD/switch/megaton}}
NRO=${NRO:-$ROOT/port/switch/fo3/fo3.nro}
VERIFY=${VERIFY:-1}
EXE_SHA256=03cf5ada02fcf789fcf4639e05127d545ff3f69363b926709b8f0c3f8ad29107
# the patched executable: an in-place patched install has it at the root of the game folder
if [ -z "${EXE:-}" ]; then
    if [ -f "$SRC/Fallout3.exe" ] && [ "$(sha256sum "$SRC/Fallout3.exe" | cut -d' ' -f1)" = "$EXE_SHA256" ]; then
        EXE="$SRC/Fallout3.exe"
    else
        EXE="$ROOT/../Fallout3_1703.exe"
    fi
fi

die() { echo "megaton: $*" >&2; exit 1; }
[ -f "$SRC/Data/Fallout3.esm" ] || die "no Fallout 3 install at \"$SRC\" (expected Data/Fallout3.esm)"
[ -f "$EXE" ] || die "missing the patched Fallout3.exe (EXE=$EXE); see README: 'Your own game files'"
have=$(sha256sum "$EXE" | cut -d' ' -f1)
[ "$have" = "$EXE_SHA256" ] || die "$EXE is not the supported 1.7.0.3 patched executable (sha256 $have)"

case "$DST" in
    *mtp:*) MTP=1 ;;
    *) MTP=0 ;;
esac

mk() {                                  # mk <relative folder>
    if [ "$MTP" = 1 ]; then kioclient mkdir "$DST/$1" >/dev/null 2>&1 || true
    else mkdir -p "$DST/$1"; fi
}
put() {                                 # put <local file> <relative path>
    if [ "$MTP" = 1 ]; then kioclient cp "file://$1" "$DST/$2" >/dev/null || die "copy failed: $2"
    else cp "$1" "$DST/$2" || die "copy failed: $2"; fi
}
same() {                                # same <local file> <relative path>
    if [ "$MTP" = 1 ]; then
        tmp=$(mktemp)
        kioclient cp "$DST/$2" "$tmp" >/dev/null 2>&1 || { rm -f "$tmp"; return 1; }
        cmp -s "$1" "$tmp"; rc=$?
        rm -f "$tmp"
        return $rc
    fi
    cmp -s "$1" "$DST/$2"
}

echo "megaton: source  $SRC"
echo "megaton: target  $DST"
mk .
mk Data
n=0
bad=0
copy_verify() {                         # copy_verify <local file> <relative path>
    put "$1" "$2"
    n=$((n + 1))
    if [ "$VERIFY" = 1 ] && ! same "$1" "$2"; then
        echo "  MISMATCH $2 (the card truncated the write; run this script again)"
        bad=$((bad + 1))
    fi
}

copy_verify "$EXE" Fallout3.exe
for ini in Fallout_default.ini Low.ini Medium.ini High.ini VeryHigh.ini; do
    if [ -f "$SRC/$ini" ]; then copy_verify "$SRC/$ini" "$ini"
    elif [ -f "$SRC/$(echo "$ini" | tr 'A-Z' 'a-z')" ]; then copy_verify "$SRC/$(echo "$ini" | tr 'A-Z' 'a-z')" "$ini"
    fi
done
# the whole Data folder, keeping its layout (bsa/esm archives, Shaders, Video, Music)
list=$(mktemp)
(cd "$SRC" && find Data -type f) > "$list"
while IFS= read -r rel; do
    folder=${rel%/*}
    [ "$folder" = "$rel" ] || mk "$folder"
    copy_verify "$SRC/$rel" "$rel"
done < "$list"
rm -f "$list"

if [ -f "$NRO" ]; then copy_verify "$NRO" megaton.nro; fi

echo "megaton: $n files copied, $bad mismatches"
[ "$bad" = 0 ] || die "some files did not arrive intact"
echo "megaton: done. Install dist/fo3.nsp (GitHub release) and start Megaton from the home menu."
