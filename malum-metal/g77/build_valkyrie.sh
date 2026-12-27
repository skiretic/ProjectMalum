#!/bin/bash
# Builds Valkyrie's shader compiler, descriptor packers and job decoder for this Mac, from the submodule
# third_party/valkyrie into build/g77/valkyrie. Needs meson and ninja, and python3 with mako, packaging and pyyaml.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SRC="${VALKYRIE:-$ROOT/third_party/valkyrie}"; O="$ROOT/build/g77"
[ -f "$SRC/meson.build" ] || git -C "$ROOT" submodule update --init --depth 1 third_party/valkyrie
SDK="$(xcrun --sdk macosx --show-sdk-path)"; CC="$(xcrun -f clang)"; CXX="$(xcrun -f clang++)"
DRM="$ROOT/malum-metal/mesa/compat/include"
mkdir -p "$O"
cat > "$O/mac.native" <<N
[binaries]
c = '$CC'
cpp = '$CXX'
objc = '$CC'
ar = '$(xcrun -f ar)'
pkg-config = '/usr/bin/false'
[built-in options]
c_args = ['-isysroot', '$SDK', '-I$DRM']
cpp_args = ['-isysroot', '$SDK', '-I$DRM']
objc_args = ['-isysroot', '$SDK']
c_link_args = ['-isysroot', '$SDK']
cpp_link_args = ['-isysroot', '$SDK']
N
[ -f "$O/valkyrie/build.ninja" ] || meson setup "$O/valkyrie" "$SRC" --native-file "$O/mac.native" --wrap-mode=nodownload \
  -Dbuildtype=debugoptimized -Db_ndebug=false -Dvulkan-drivers=broadcom -Dgallium-drivers= -Dtools=panfrost \
  -Dpanfrost-rust=false -Dllvm=disabled -Dplatforms= -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false \
  -Dgles1=disabled -Dgles2=disabled -Dvulkan-layers= -Dzstd=disabled -Dexpat=enabled -Dxmlconfig=disabled \
  -Dlibunwind=disabled -Dlmsensors=disabled -Dvalgrind=disabled -Dbuild-tests=false -Dvideo-codecs= -Dperfetto=false
ninja -C "$O/valkyrie" "$@"
