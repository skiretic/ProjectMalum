#!/bin/bash
# SPDX-License-Identifier: MIT
# Builds Valkyrie's shader compiler, descriptor packers and job decoder for this Mac, from the submodule
# third_party/valkyrie into build/g77/valkyrie. Needs meson and ninja, and python3 with mako, packaging and pyyaml.
# PLUGIN=1 builds only the libraries that the Metal plug-in links, for the device's cores and without assertions, into
# build/g77/valkyrie-plugin. After drivers/v3d71/metal/mesa/build.sh, by Cosmo for Pectin and cam396 for Malum (both MIT).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../../.." && pwd)"
SRC="${VALKYRIE:-$ROOT/third_party/valkyrie}"; O="$ROOT/build/g77"
[ -f "$SRC/meson.build" ] || git -C "$ROOT" submodule update --init --depth 1 third_party/valkyrie
SDK="$(xcrun --sdk macosx --show-sdk-path)"; CC="$(xcrun -f clang)"; CXX="$(xcrun -f clang++)"
DRM="$ROOT/drivers/v3d71/metal/mesa/compat/include"
B=valkyrie NDEBUG=false CPU=
if [ -n "${PLUGIN:-}" ]; then B=valkyrie-plugin NDEBUG=true CPU="'-arch', 'arm64', '-mcpu=cortex-a76', '-mmacosx-version-min=15.0', "; fi
mkdir -p "$O"
cat > "$O/$B.native" <<N
[binaries]
c = '$CC'
cpp = '$CXX'
objc = '$CC'
ar = '$(xcrun -f ar)'
pkg-config = '/usr/bin/false'
[built-in options]
c_args = [$CPU'-isysroot', '$SDK', '-I$DRM']
cpp_args = [$CPU'-isysroot', '$SDK', '-I$DRM']
objc_args = [$CPU'-isysroot', '$SDK']
c_link_args = [$CPU'-isysroot', '$SDK']
cpp_link_args = [$CPU'-isysroot', '$SDK']
N
[ -f "$O/$B/build.ninja" ] || meson setup "$O/$B" "$SRC" --native-file "$O/$B.native" --wrap-mode=nodownload \
  -Dbuildtype=debugoptimized -Db_ndebug=$NDEBUG -Dvulkan-drivers=broadcom -Dgallium-drivers= -Dtools=panfrost \
  -Dpanfrost-rust=false -Dllvm=disabled -Dplatforms= -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false \
  -Dgles1=disabled -Dgles2=disabled -Dvulkan-layers= -Dzstd=disabled -Dexpat=enabled -Dxmlconfig=disabled \
  -Dlibunwind=disabled -Dlmsensors=disabled -Dvalgrind=disabled -Dbuild-tests=false -Dvideo-codecs= -Dperfetto=false
if [ -n "${PLUGIN:-}" ] && [ $# = 0 ]; then
  P=src/panfrost C=src/panfrost/compiler
  set -- $P/lib/libpan-{arch,format}-v9.a $P/model/libpanfrost_model_lib.a $P/shared/libpanfrost_shared.a $C/libpanfrost_compiler.a \
    $C/bifrost/{libpanfrost_bifrost,libpanfrost_bifrost_disasm,valhall/libpanfrost_valhall_disasm}.a \
    $C/midgard/{libpanfrost_midgard,libpanfrost_midgard_disasm}.a src/compiler/nir/libnir.a \
    src/compiler/libcompiler.a src/util/libmesa_util.a src/util/blake3/libblake3.a src/c11/impl/libmesa_util_c11.a
fi
ninja -C "$O/$B" "$@"
