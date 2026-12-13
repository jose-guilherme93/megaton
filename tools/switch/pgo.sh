#!/bin/sh
# PGO: pulls the profile counters a PGO=gen build wrote on the console (sdmc:/src/local/pgo) into local/pgo, which the
# build container sees as /src/local/pgo, so that `make PGO=use` can use them.
#
#   tools/switch/pgo.sh pull            # over DBI's MTP (the console must be in its MTP responder)
#   tools/switch/pgo.sh pull /mnt/sd/src/local/pgo
#   tools/switch/pgo.sh count           # what was pulled so far
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
DST=$ROOT/local/pgo
cmd=${1:-pull}

if [ "$cmd" = count ]; then
    n=$(find "$DST" -name '*.gcda' 2>/dev/null | wc -l)
    echo "pgo: $n profile files in $DST"
    exit 0
fi

src=${2:-}
[ "$cmd" = pull ] || { echo "usage: tools/switch/pgo.sh pull [mtp|<path to src/local/pgo>]" >&2; exit 2; }

rm -rf "$DST"
mkdir -p "$DST"
if [ -z "$src" ] || [ "$src" = mtp ]; then
    kioclient cp "mtp:/DBI MTP Responder/1: Cartão SD/src/local/pgo" "file://$DST" || {
        echo "pgo: MTP copy failed (is DBI's MTP responder on?)" >&2; exit 1; }
else
    [ -d "$src" ] || { echo "pgo: no such folder: $src" >&2; exit 1; }
    cp -R "$src/." "$DST/"
fi
# KIO copies the folder itself into the destination: flatten if it landed as pgo/pgo
if [ -d "$DST/pgo" ] && [ ! -d "$DST/src" ]; then
    mv "$DST/pgo" "$DST/tmp" && rmdir "$DST/pgo" 2>/dev/null || true
    mv "$DST/tmp/." "$DST/" 2>/dev/null || true
    rmdir "$DST/tmp" 2>/dev/null || true
fi
n=$(find "$DST" -name '*.gcda' | wc -l)
echo "pgo: $n profile files in $DST"
[ "$n" -gt 0 ] || { echo "pgo: nothing to use; run the PGO=gen build on the console for a while first" >&2; exit 1; }
echo "pgo: now build with:  sh tools/switch/build.sh port/switch/fo3 make clean && sh tools/switch/build.sh port/switch/fo3 make -j6 PGO=use"
