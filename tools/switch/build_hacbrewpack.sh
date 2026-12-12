#!/bin/sh
# Builds hacBrewPack (the NSP packer used by tools/switch/make_nsp.sh) into local/tools/hacbrewpack.
# The original The-4n repository is gone; rlaphoenix/hacBrewPack is a source mirror of v3.05.
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
DIR=$ROOT/local/tools/hacbrewpack
if [ ! -d "$DIR" ]; then
    mkdir -p "$(dirname "$DIR")"
    git clone --depth 1 https://github.com/rlaphoenix/hacBrewPack.git "$DIR"
fi
cd "$DIR"
[ -f config.mk ] || cp config.mk.template config.mk
make -j4
ls -lh "$DIR/hacbrewpack"
