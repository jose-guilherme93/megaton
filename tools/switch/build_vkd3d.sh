#!/bin/sh
# vkd3d-shader 1.19 cross-built for the Switch 1 (devkitA64 + libnx), with tools/vkd3d_patches applied. This is the
# static shader translator the Vulkan renderer links (port/switch/fo3/Makefile: VKD3D = local/dl/vkd3d/switch/vkd3d-1.19).
#
#   tools/switch/build_vkd3d.sh
#
# Uses the switch-dev image (devkitA64 + libnx + Mesa NVK's loaderless libvulkan.a in portlibs/switch). Downloads the
# vkd3d release tarball (checked against its sha256) and the SPIR-V headers into local/dl/vkd3d.
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
DL=$ROOT/local/dl/vkd3d
VKD3D_URL=https://dl.winehq.org/vkd3d/source/vkd3d-1.19.tar.xz
VKD3D_SHA=034613605baab8ba84674f8d272cf22b5e86bc6bc03fc5728ef9bce07308baa6
SPIRV_TAG=vulkan-sdk-1.4.309.0
mkdir -p "$DL"
cd "$DL"
[ -f vkd3d-1.19.tar.xz ] || curl -fL -o vkd3d-1.19.tar.xz "$VKD3D_URL"
echo "$VKD3D_SHA  vkd3d-1.19.tar.xz" | sha256sum -c -
if [ ! -d spirvh/spirv ]; then
    rm -rf spirvh SPIRV-Headers-*
    curl -fL "https://github.com/KhronosGroup/SPIRV-Headers/archive/refs/tags/$SPIRV_TAG.tar.gz" | tar xz
    mkdir -p spirvh
    cp -r "SPIRV-Headers-$SPIRV_TAG/include/spirv" spirvh/
    rm -rf "SPIRV-Headers-$SPIRV_TAG"
fi
rm -rf switch
mkdir -p switch
tar -C switch -xf vkd3d-1.19.tar.xz
for p in "$ROOT"/tools/vkd3d_patches/*.patch; do
    echo "patch $(basename "$p")"
    patch -d switch/vkd3d-1.19 -p1 -s < "$p"
done
exec podman run --rm -v "$ROOT:/src" -w /src/local/dl/vkd3d/switch/vkd3d-1.19 -e DEVKITPRO=/opt/devkitpro \
    fo3-switch-dev bash -lc '
    set -e
    source /opt/devkitpro/switchvars.sh >/dev/null 2>&1
    export PATH=/opt/devkitpro/devkitA64/bin:/opt/devkitpro/tools/bin:$PATH
    ac_cv_lib_soname_vulkan=libvulkan.a ./configure --host=aarch64-none-elf CC=aarch64-none-elf-gcc \
        CPPFLAGS="-I/src/local/dl/vkd3d/spirvh -I/opt/devkitpro/portlibs/switch/include" \
        CFLAGS="-march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIC -ftls-model=local-exec -O2 -g -ffunction-sections -fdata-sections -D__SWITCH__" \
        --disable-tests --disable-doxygen-doc --without-ncurses --without-xcb --disable-shared --enable-static \
        > ../configure.log
    make include/private/vkd3d_version.h libs/vkd3d-shader/hlsl.tab.h libs/vkd3d-shader/preproc.tab.h > ../make.log 2>&1
    make -j"${JOBS:-6}" libvkd3d-shader.la >> ../make.log 2>&1 || { tail -40 ../make.log; exit 1; }
    ls -l .libs/libvkd3d-shader.a
'
