#!/bin/sh
# Runs a command (default: make) in a directory of this repository, inside the Switch 1 toolchain image
# (tools/switch/Containerfile: devkitA64 + libnx + Mesa NVK's loaderless libvulkan.a + Perl JSON). The repository is
# mounted at /src; files the build writes keep the caller's ownership (podman's rootless user namespace).
#   tools/switch/build.sh port/switch/fo3            # make -j6
#   tools/switch/build.sh port/switch/fo3 make clean
set -eu
root=$(cd "$(dirname "$0")/../.." && pwd)
dir=${1:-.}
shift || true
[ $# -gt 0 ] || set -- make -j6
exec podman run --rm -v "$root:/src" -w "/src/$dir" -e DEVKITPRO=/opt/devkitpro fo3-switch-dev \
    bash -lc '. /opt/devkitpro/switchvars.sh >/dev/null 2>&1; export PATH=/opt/devkitpro/tools/bin:$PATH; exec "$@"' bash "$@"
