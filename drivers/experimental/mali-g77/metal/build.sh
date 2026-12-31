#!/bin/bash
# SPDX-License-Identifier: MIT
# drivers/experimental/mali-g77/metal/build.sh [TEST...]: the renderer's back end for the Mali-G77 and its tests, into build/g77.
#   desc        descriptors against the packers that Mesa generates
#   jm          job queue, faults and resets against a model of the job manager; and jm_extra, where it also moves between any two accesses
#   heap        the size of the tiler's heap: counting, sizes, what is learnt from marks; with mistakes that must be found
#   passbufs    how a pass finds its buffers (mfcs/pass_buffers.inc); "passbufs search", as it was before the table, has to fail
#   service     buffers and job queue at their edges, on a software Mali-G77
#   compositor  the compositor's own pixel test (tests/graphics/test_mfws.c) on a software Mali-G77
#   frame       whole desktop frames, turned and scaled onto the panel, on the same
#   kernels     Metal kernels and drawing from AIR (tests/graphics/test_mfcs.c) on the same; needs LLVM
#   tiled       copies of textures in tiles (mfv9_tiled.c) against Mesa's layouts, on the same; "tiled break": with deliberate faults
#   plugin      the back end for MalumG77Metal.bundle (build_g77_metal.py): libg77.a, and plugin.libs with what it needs.
#               With VALKYRIE_BUILD of build_valkyrie.sh PLUGIN=1
#   device      compositor and frame as programs for a macOS whose kext runs with malum_gpu=7: for root, without display
#   turn        the display driver's shader (drivers/experimental/mt6893/mt6893_turn_shader.h) is what its source gives, and its job turns a picture right
#   host        the plug-in itself, loaded into a program of this Mac, on the software Mali-G77: RenderBox draws with it as with
#               this Mac's GPU, and IconServices makes app icons; Core Image, Core Animation, OpenGL ES. build/g77/host/renderbox MalumG77Metal.bundle [FOLDER]
#   trouble     jobs that fault or hang on purpose while others use the GPU (tests/g77/trouble.m), for this Mac and for the device
#   qemu        the software Mali-G77 as the GPU of a macOS in QEMU (tests/g77/qemu_gpu.cpp), without sanitizers
# Without a name, all but the last four. Builds only; run them from build/g77. SAN= builds without sanitizers.
# Needs build_valkyrie.sh first.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../../.." && pwd)"
M="${VALKYRIE:-$ROOT/third_party/valkyrie}"; O="$ROOT/build/g77"; B="${VALKYRIE_BUILD:-$O/valkyrie}"
G="$ROOT/drivers/experimental/mali-g77/metal"; T="$ROOT/tests/g77"; MM="$ROOT/drivers/v3d71/metal"; K="$ROOT/drivers/experimental/mali-g77"; MT="$ROOT/drivers/experimental/mt6893"
KI="-I$K -I$MT -I$ROOT/core/kext -I$ROOT/drivers/v3d71 -I$ROOT/drivers/bcm2712 -I$ROOT/boards/experimental/retroid-pocket-4-pro/kext"
mkdir -p "$O/obj"
# the defines that meson uses for this Mesa, with its assertions on
DEFS="$(python3 - "$B/compile_commands.json" <<'P'
import json, shlex, sys
args = next(shlex.split(c['command']) for c in json.load(open(sys.argv[1])) if c['file'].endswith('pan_compiler.c'))
print(' '.join(shlex.quote(a) for a in args if a.startswith('-D') and a != '-DNDEBUG'))
P
)"
SAN="${SAN--fsanitize=address,undefined -fno-sanitize=alignment}"
INC="-I$G -I$T -I$ROOT/drivers/v3d71/air2v3d/runtime -I$MM/v3d -I$MM/compositor $KI -I$MM/mesa/compat/include"
for d in include src src/panfrost src/panfrost/lib src/panfrost/model src/panfrost/compiler src/compiler/nir src/gallium/include src/broadcom; do INC+=" -I$M/$d"; done
for d in src src/compiler src/compiler/nir src/panfrost src/panfrost/compiler src/broadcom src/broadcom/cle; do INC+=" -I$B/$d"; done
INC+=" -I$MM"
WARN="-Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-gnu-variable-sized-type-not-at-end -Wno-missing-field-initializers"
cc() { # OBJECT SOURCE options: ours
  local o="$O/obj/$1.o" s="$2"; shift 2
  eval clang -arch arm64 -O1 -g -std=gnu11 -D_DARWIN_C_SOURCE -DMALUM_G77_METAL -DMALUM_GRAPHICS_DIAGNOSTICS=0 "$DEFS" $INC "$@" -c '"$s"' -o '"$o"'
}
cxx() { # OBJECT SOURCE options
  local o="$O/obj/$1.o" s="$2"; shift 2
  clang++ -arch arm64 -O2 -g -std=c++20 $WARN -Wno-c99-designator -Wno-missing-designated-field-initializers $SAN -I"$T" -I"$G" $KI -I"$MM/v3d" "$@" -c "$s" -o "$o"
}
P="$B/src/panfrost"
LIBS=("$P"/genxml/libpan*.a $(find "$P" -name "*disasm*.a") "$P"/{lib/libpan-arch-v9.a,lib/libpan-format-v9.a,model/libpanfrost_model_lib.a,shared/libpanfrost_shared.a}
  "$P"/compiler/libpanfrost_compiler.a "$P"/compiler/bifrost/libpanfrost_bifrost.a "$P"/compiler/midgard/libpanfrost_midgard.a
  "$B"/src/compiler/nir/libnir.a "$B"/src/compiler/libcompiler.a "$B"/src/util/libmesa_util.a "$B"/src/util/blake3/libblake3.a "$B"/src/c11/impl/libmesa_util_c11.a)
# names what makes the shaders: a cache on disk is only good for the same (mfv9_cache.c)
COMPILER="$({ shasum "${LIBS[@]}" "$G"/*.[ch] "$ROOT"/drivers/v3d71/air2v3d/runtime/*.[ch]* "$ROOT"/drivers/v3d71/air2v3d/runtime/mfcs/* \
  | cut -d' ' -f1; "${LLVM_CONFIG:-/opt/homebrew/opt/llvm/bin/llvm-config}" --version; } | shasum | cut -c1-32)"
# G77_COMPILER_ID=... keeps the name of an earlier build whose shaders are the same byte for byte: compare them first
COMPILER="${G77_COMPILER_ID:-$COMPILER}"
objects() { local f; for f; do echo "$O/obj/$f.o"; done; }
link() { local out="$O/$1"; shift; clang++ -arch arm64 $SAN -o "$out" "$@" -lz -lexpat -Wl,-dead_strip; }

BACKEND=(mfv9_cache mfv9_shader mfv9_compute mfv9_render mfv9_tiled mfv9_job mfv9_device mfv9_present air2mali v3d_device iokit mfws pan_blend offline)
GPU=(nir_exec soft_gpu iokit_host g77_jm g77_service)
backend() { # options
  local f SAN="$SAN $* -DMFV9_COMPILER_ID='\"$COMPILER\"'"
  for f in cache shader compute render tiled job device present; do cc mfv9_$f "$G/mfv9_$f.c" $SAN $WARN; done
  cc air2mali "$G/air2mali.c" $SAN $WARN -Wno-unused-function
  # buffers and statistics are the V3D device's
  cc v3d_device "$MM/v3d/mfv3d_device.c" $SAN -w
  cc iokit "$MM/v3d/mfv3d_iokit.c" $SAN -w
  cc offline "$MM/v3d/mfv3d_offline.c" $SAN -w
  cc mfws "$MM/compositor/mfws.c" $SAN -w
  cc pan_blend "$M/src/panfrost/lib/pan_blend.c" -w "$@"
}
simulator() {
  cc nir_exec "$T/nir_exec.c" $SAN -Wall -Wno-gnu-variable-sized-type-not-at-end -O2
  for f in "$T"/soft_gpu.cpp "$T"/iokit_host.cpp "$K"/g77_jm.cpp "$K"/g77_service.cpp; do cxx "$(basename "$f" .cpp)" "$f"; done
}
air() { # options: Metal functions from AIR, and the LLVM that reads them
  LLVM_CONFIG="${LLVM_CONFIG:-/opt/homebrew/opt/llvm/bin/llvm-config}"
  local a="$ROOT/drivers/v3d71/air2v3d/runtime" i; i="$("$LLVM_CONFIG" --includedir)"
  for f in air2nir air_math air_bc air_stitch air_reflect mfcs mfcs_zstd_stubs; do cc $f "$a/$f.c" -w -I"$i" -DMALUM_G77_METAL "$@"; done
  clang++ -arch arm64 -std=c++17 -fno-rtti -fno-exceptions -DNDEBUG -O2 "$@" -I"$i" -c "$a/air2nir_passes.cpp" -o "$O/obj/air2nir_passes.o"
  AIR_LIBS=("-L$("$LLVM_CONFIG" --libdir)" $("$LLVM_CONFIG" --link-static --libs core bitreader ipo instcombine scalaropts transformutils analysis target))
}
AIR=(air2nir air_math air_bc air_stitch air_reflect mfcs mfcs_zstd_stubs air2nir_passes)
[ $# -gt 0 ] || set -- desc cache health heap passbufs jm service turn compositor frame tiled
done_backend=
for t; do
  case $t in
  desc) cc desc_test "$T/desc_test.c" -w; SAN= link desc $(objects desc_test) "${LIBS[@]}" ;;
  plugin)
    O="$O/plugin"; mkdir -p "$O/obj"
    FLAGS=(-O2 -mcpu=cortex-a76 -mmacosx-version-min=15.0 -isysroot "$(xcrun --sdk macosx --show-sdk-path)" -DNDEBUG
           "-DMALUM_GRAPHICS_DIAGNOSTICS=${MALUM_GRAPHICS_DIAGNOSTICS:-0}" -Wno-macro-redefined -fno-math-errno -fno-trapping-math -fno-common)
    SAN= backend "${FLAGS[@]}"
    air "${FLAGS[@]}"
    rm -f "$O/libg77.a"; ar rcs "$O/libg77.a" $(objects "${BACKEND[@]}")
    for f in "${LIBS[@]}"; do case "$f" in */genxml/*) ;; *) echo "$f" ;; esac; done > "$O/plugin.libs" ;; # not the job decoder
  qemu)
    SAN= cc nir_exec_fast "$T/nir_exec.c" -Wall -Wno-gnu-variable-sized-type-not-at-end -O3
    SAN= cxx soft_gpu_fast "$T/soft_gpu.cpp" -O3; SAN= cxx qemu_gpu "$T/qemu_gpu.cpp"
    SAN= link qemu_gpu $(objects nir_exec_fast soft_gpu_fast qemu_gpu) "${LIBS[@]}"
    SAN= cxx g77_jm_plain "$K/g77_jm.cpp"; SAN= cxx qemu_gpu_test "$T/qemu_gpu_test.cpp"
    SAN= link qemu_test $(objects nir_exec_fast soft_gpu_fast qemu_gpu_test g77_jm_plain) "${LIBS[@]}"; "$O/qemu_test" ;;
  host)
    ( SAN= ; O="$O/host"; mkdir -p "$O/obj"; D=()
      for f in ConnectCallMethod ConnectCallScalarMethod ConnectCallStructMethod ConnectMapMemory64 ConnectUnmapMemory64 ServiceGetMatchingService ServiceOpen ServiceClose ObjectRelease; do D+=("-DIO$f=sim_IO$f"); done
      cc nir_exec "$T/nir_exec.c" -Wall -Wno-gnu-variable-sized-type-not-at-end -O3
      for f in "$T"/soft_gpu.cpp "$T"/iokit_host.cpp "$K"/g77_jm.cpp "$K"/g77_service.cpp; do cxx "$(basename "$f" .cpp)" "$f" "${D[@]}" -O3; done
      cc host_shim "$T/host_shim.c"
      link libhostgpu.dylib -dynamiclib -install_name @rpath/libhostgpu.dylib $(objects host_shim "${GPU[@]}") "${LIBS[@]}" -framework IOKit -framework CoreFoundation -framework IOSurface
      for f in renderbox icons coreimage layers depth16 commits rewrite choose queue_order split_queue levels texture_clean tiled tiled_speed scheduled handler_order one_layer astc pack anisotropic depth_output depth_clip buffer_end heap_use heap_again many_buffers stalls failed given_up surface_imports; do clang -arch arm64 -fno-objc-arc -g -w -o "$O/$f" "$T/$f.m" "$O/libhostgpu.dylib" -Wl,-rpath,"$O" -framework AppKit -framework CoreImage -framework QuartzCore -framework IOSurface -framework Metal; done
      clang -arch arm64 -fno-objc-arc -g -w -o "$O/targets" "$T/targets.m" "$O/libhostgpu.dylib" -Wl,-rpath,"$O" -framework AppKit -framework SceneKit -framework Metal
      clang -arch arm64 -fno-objc-arc -g -w -o "$O/edges" "$T/edges.m" "$O/libhostgpu.dylib" -Wl,-rpath,"$O" -framework AppKit -framework SceneKit -framework Metal
      clang -arch arm64 -fno-objc-arc -O1 -w -DDEVICE -mmacosx-version-min=15.0 -o "$O/rewrite-device" "$T/rewrite.m" -framework IOKit -framework Metal -framework Foundation
      clang -arch arm64 -fno-objc-arc -O1 -w -DDEVICE -mmacosx-version-min=15.0 -o "$O/heap_use-device" "$T/heap_use.m" -framework IOKit -framework Metal -framework Foundation
      clang -arch arm64 -fno-objc-arc -O1 -w -DDEVICE -mmacosx-version-min=15.0 -o "$O/depth_clip-device" "$T/depth_clip.m" -framework Metal -framework Foundation
      for f in tiled tiled_speed many_buffers stalls heap_again; do clang -arch arm64 -fno-objc-arc -O1 -w -DDEVICE -mmacosx-version-min=15.0 -o "$O/$f-device" "$T/$f.m" -framework IOKit -framework IOSurface -framework Metal -framework Foundation; done
      clang -arch arm64 -fno-objc-arc -O1 -w -DDEVICE -mmacosx-version-min=15.0 -o "$O/edges-device" "$T/edges.m" -framework AppKit -framework SceneKit -framework IOKit -framework Metal
      clang -arch arm64 -fobjc-arc -O1 -g -w -o "$O/bc" "$T/bc.m" "$O/libhostgpu.dylib" -Wl,-rpath,"$O" -framework Foundation -framework Metal -framework MetalKit -framework IOSurface
      clang -arch arm64 -fobjc-arc -O1 -w -DDEVICE -mmacosx-version-min=15.0 -o "$O/bc-device" "$T/bc.m" -framework Foundation -framework Metal -framework MetalKit -framework IOKit
      clang -arch arm64 -fobjc-arc -O1 -Wall -Wextra -mmacosx-version-min=15.0 -o "$O/presented-device" "$T/presented.m" -framework AppKit -framework QuartzCore -framework Metal
      # OpenGL ES, through the ANGLE of a browser on this Mac: angle FOLDER PLUGIN.bundle
      clang -arch arm64 -dynamiclib -fno-objc-arc -w -o "$O/libourdevice.dylib" "$T/our_device.m" -install_name @rpath/libourdevice.dylib -framework Foundation -framework Metal
      clang -arch arm64 -fno-objc-arc -g -w -I"$M/include" -o "$O/angle" "$T/angle.m" "$O/libourdevice.dylib" "$O/libhostgpu.dylib" -Wl,-rpath,"$O" -Wl,-rpath,/Applications/Firefox.app/Contents/MacOS -framework Foundation -framework Metal
      clang -arch arm64 -fno-objc-arc -g -w -I"$M/include" -o "$O/aquarium" "$T/aquarium.m" "$O/libourdevice.dylib" "$O/libhostgpu.dylib" -Wl,-rpath,"$O" -framework Foundation -framework ImageIO -framework CoreGraphics -framework Metal
      clang -arch arm64 -fno-objc-arc -O1 -w -DDEVICE -mmacosx-version-min=15.0 -I"$M/include" -o "$O/aquarium-device" "$T/aquarium.m" "$O/libourdevice.dylib" -Wl,-rpath,@executable_path -framework Foundation -framework ImageIO -framework CoreGraphics -framework IOKit -framework Metal
      clang -arch arm64 -fno-objc-arc -g -w -o "$O/maps" "$T/maps.m" "$O/libourdevice.dylib" "$O/libhostgpu.dylib" -Wl,-rpath,"$O" -framework AppKit -framework MapKit -framework CoreLocation -framework IOKit -framework Metal
      # Apple's OpenGL: opengl PLUGIN.bundle list|draw|answers|families, and opengl-device list|draw|window
      clang -arch arm64 -fno-objc-arc -g -w -o "$O/opengl" "$T/opengl.m" "$O/libourdevice.dylib" "$O/libhostgpu.dylib" -Wl,-rpath,"$O" -framework AppKit -framework QuartzCore -framework OpenGL -framework IOSurface -framework Metal
      clang -arch arm64 -fno-objc-arc -O1 -w -DDEVICE -mmacosx-version-min=15.0 -o "$O/opengl-device" "$T/opengl.m" -framework AppKit -framework QuartzCore -framework OpenGL -framework Metal
      # Apple's OpenCL: opencl PLUGIN.bundle, and opencl-device
      clang -arch arm64 -fno-objc-arc -g -w -o "$O/opencl" "$T/opencl.m" "$O/libourdevice.dylib" "$O/libhostgpu.dylib" -Wl,-rpath,"$O" -framework Foundation -framework OpenCL -framework Metal
      clang -arch arm64 -fno-objc-arc -O1 -w -DDEVICE -mmacosx-version-min=15.0 -o "$O/opencl-device" "$T/opencl.m" -framework Foundation -framework OpenCL -framework Metal ) ;;
  programs) # which program draws with the GPU: gpu_programs.h
    clang -Wall -Wextra -Werror $SAN -I"$MM" "$T/programs_test.c" -o "$O/programs"; "$O/programs" ;;
  cache)
    cc mfv9_cache "$G/mfv9_cache.c" $SAN $WARN "-DMFV9_COMPILER_ID='\"$COMPILER\"'"; cc cache_test "$T/cache_test.c" $SAN $WARN
    link cache $(objects mfv9_cache cache_test) "${LIBS[@]}" ;;
  turn)
    cc air2mali "$G/air2mali.c" $SAN $WARN -Wno-unused-function; cc turn_shader "$T/turn_shader.c" $SAN $WARN
    link turn_shader $(objects turn_shader air2mali) "${LIBS[@]}"
    "$O/turn_shader" "$O/turn_shader.h" > "$O/turn_shader.txt"
    cmp "$O/turn_shader.h" "$MT/mt6893_turn_shader.h" || { echo "another shader: copy $O/turn_shader.h over the kept one if that is wanted"; [ -n "${G77_NEW_TURN:-}" ] && cp "$O/turn_shader.h" "$MT/mt6893_turn_shader.h"; }
    simulator; cxx turn_test "$T/turn_test.cpp"
    link turn $(objects turn_test "${GPU[@]}") "${LIBS[@]}" -framework IOKit -framework CoreFoundation -framework IOSurface ;;
  heap) # how large a job's tiler heap is; "heap 1" to "heap N" put a mistake in, and each must be found
    clang -std=gnu11 -Wall -Wextra -Werror $SAN -I"$G" "$T/heap_test.c" -o "$O/heap"; "$O/heap" ;;
  passbufs)
    clang -std=gnu11 -O1 -Wall -Wextra -Werror $SAN -I"$ROOT/drivers/v3d71/air2v3d/runtime" -I"$MM/v3d" "$T/pass_buffers_test.c" -o "$O/passbufs"; "$O/passbufs" ;;
  health) cc health_test "$T/health_test.c" $SAN $WARN; link health $(objects health_test) ;;
  jm)
    cxx g77_jm "$K/g77_jm.cpp"
    for f in jm jm_extra; do cxx ${f}_test "$T/${f}_test.cpp"; link $f $(objects g77_jm ${f}_test); done ;;
  service)
    simulator; cxx service_test "$T/service_test.cpp"
    link service $(objects service_test "${GPU[@]}") "${LIBS[@]}" -framework IOKit -framework CoreFoundation -framework IOSurface ;;
  compositor | frame)
    [ -n "$done_backend" ] || { backend; simulator; }; done_backend=1
    if [ $t = frame ]; then s="$T/frame.c"; else s="$ROOT/tests/graphics/test_mfws.c"; fi
    cc "test_$t" "$s" $SAN -w -I"$ROOT/tests/graphics"
    link $t $(objects "test_$t" "${BACKEND[@]}" "${GPU[@]}") "${LIBS[@]}" -framework IOKit -framework CoreFoundation -framework IOSurface ;;
  tiled)
    [ -n "$done_backend" ] || { backend; simulator; }; done_backend=1
    cc tiled_test "$T/tiled_test.c" $SAN $WARN
    for f in layout props util; do cc pan_$f "$M/src/panfrost/lib/pan_$f.c" -w; done
    link tiled $(objects tiled_test pan_layout pan_props pan_util "${BACKEND[@]}" "${GPU[@]}") "${LIBS[@]}" -framework IOKit -framework CoreFoundation -framework IOSurface ;;
  kernels)
    [ -n "$done_backend" ] || { backend; simulator; }; done_backend=1
    air $SAN; cc test_mfcs "$ROOT/tests/graphics/test_mfcs.c" $SAN -w -I"$ROOT/tests/graphics"
    link kernels $(objects test_mfcs "${BACKEND[@]}" "${GPU[@]}" "${AIR[@]}") "${LIBS[@]}" "${AIR_LIBS[@]}" -framework IOKit -framework CoreFoundation -framework IOSurface ;;
  air)
    [ -n "$done_backend" ] || { backend; simulator; }; done_backend=1
    air $SAN; cc air_test "$T/air_test.c" $SAN -w
    link air_test $(objects air_test "${BACKEND[@]}" "${GPU[@]}" "${AIR[@]}") "${LIBS[@]}" "${AIR_LIBS[@]}" -framework IOKit -framework CoreFoundation -framework IOSurface
    "$("$LLVM_CONFIG" --bindir)/llvm-as" "$ROOT/tests/graphics/air-unit/ushort_ids.ll" -o "$O/ushort_ids.bc"
    "$O/air_test" "$O/ushort_ids.bc" ushort_ids ;;
  triangles) # are any lost when jobs overlap? For the software GPU, and for the real one
    ( SAN= ; backend; simulator; cc test_triangles "$T/triangles.c" -w -I"$ROOT/tests/graphics"
      link triangles $(objects test_triangles "${BACKEND[@]}" "${GPU[@]}") "${LIBS[@]}" -framework IOKit -framework CoreFoundation -framework IOSurface
      link device-triangles $(objects test_triangles "${BACKEND[@]}") "${LIBS[@]}" -framework IOKit -framework CoreFoundation -framework IOSurface
      codesign -f -s - "$O/device-triangles" ); done_backend= ;;
  trouble) # jobs that fault or hang on purpose, next to others that must not suffer: trouble-device is for macOS with malum_gpu=7
    simulator; cc trouble "$T/trouble.m" $SAN $WARN
    link trouble $(objects trouble "${GPU[@]}") "${LIBS[@]}" -framework IOKit -framework CoreFoundation -framework IOSurface -framework Foundation -framework Metal
    clang -arch arm64 -fno-objc-arc -O1 -Wall -Wextra -mmacosx-version-min=15.0 -I"$G" -I"$ROOT/drivers/v3d71" -o "$O/trouble-device" "$T/trouble.m" -framework Foundation -framework Metal -framework IOKit
    codesign -f -s - "$O/trouble-device" ;;
  device)
    ( SAN= ; backend; for f in frame compositor; do
      if [ $f = frame ]; then s="$T/frame.c"; else s="$ROOT/tests/graphics/test_mfws.c"; fi
      cc "test_$f" "$s" -w -I"$ROOT/tests/graphics"
      link "device-$f" $(objects "test_$f" "${BACKEND[@]}") "${LIBS[@]}" -framework IOKit -framework CoreFoundation -framework IOSurface
      codesign -f -s - "$O/device-$f"
    done ); done_backend= ;;
  *) echo "no test $t" >&2; exit 2 ;;
  esac
done
