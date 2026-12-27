#!/bin/bash
# malum-metal/g77/build.sh [TEST...]: the renderer's back end for the Mali-G77 and its tests, into build/g77.
#   desc        descriptors against the packers that Mesa generates
#   jm          job queue, faults and resets against a model of the job manager
#   compositor  the compositor's own pixel test (tests/graphics/test_mfws.c) on a software Mali-G77
#   frame       whole desktop frames, turned and scaled onto the panel, on the same
# Without a name, all of them. Builds only; run them from build/g77. SAN= builds without sanitizers.
# Needs build_valkyrie.sh first.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
M="${VALKYRIE:-$ROOT/third_party/valkyrie}"; O="$ROOT/build/g77"; B="${VALKYRIE_BUILD:-$O/valkyrie}"
G="$ROOT/malum-metal/g77"; T="$ROOT/tests/g77"; MM="$ROOT/malum-metal"; K="$ROOT/malum-kext"
mkdir -p "$O/obj"
# the defines that meson uses for this Mesa, with its assertions on
DEFS="$(python3 - "$B/compile_commands.json" <<'P'
import json, shlex, sys
args = next(shlex.split(c['command']) for c in json.load(open(sys.argv[1])) if c['file'].endswith('pan_compiler.c'))
print(' '.join(shlex.quote(a) for a in args if a.startswith('-D') and a != '-DNDEBUG'))
P
)"
SAN="${SAN--fsanitize=address,undefined -fno-sanitize=alignment}"
INC="-I$G -I$T -I$ROOT/malum-air2v3d/runtime -I$MM/v3d -I$MM/compositor -I$K -I$MM/mesa/compat/include"
for d in include src src/panfrost src/panfrost/lib src/panfrost/model src/panfrost/compiler src/compiler/nir src/gallium/include src/broadcom; do INC+=" -I$M/$d"; done
for d in src src/compiler src/compiler/nir src/panfrost src/panfrost/compiler src/broadcom src/broadcom/cle; do INC+=" -I$B/$d"; done
INC+=" -I$MM"
WARN="-Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-gnu-variable-sized-type-not-at-end -Wno-missing-field-initializers"
cc() { # OBJECT SOURCE options: ours
  local o="$O/obj/$1.o" s="$2"; shift 2
  eval clang -arch arm64 -O1 -g -std=gnu11 -D_DARWIN_C_SOURCE -DMALUM_GRAPHICS_DIAGNOSTICS=0 "$DEFS" $INC "$@" -c '"$s"' -o '"$o"'
}
cxx() { # OBJECT SOURCE options
  local o="$O/obj/$1.o" s="$2"; shift 2
  clang++ -arch arm64 -O2 -g -std=c++20 $WARN -Wno-c99-designator -Wno-missing-designated-field-initializers $SAN -I"$T" -I"$G" -I"$K" -I"$MM/v3d" "$@" -c "$s" -o "$o"
}
P="$B/src/panfrost"
LIBS=("$P"/genxml/libpan*.a $(find "$P" -name "*disasm*.a") "$P"/{lib/libpan-arch-v9.a,lib/libpan-format-v9.a,model/libpanfrost_model_lib.a,shared/libpanfrost_shared.a}
  "$P"/compiler/libpanfrost_compiler.a "$P"/compiler/bifrost/libpanfrost_bifrost.a "$P"/compiler/midgard/libpanfrost_midgard.a
  "$B"/src/compiler/nir/libnir.a "$B"/src/compiler/libcompiler.a "$B"/src/util/libmesa_util.a "$B"/src/util/blake3/libblake3.a "$B"/src/c11/impl/libmesa_util_c11.a)
objects() { local f; for f; do echo "$O/obj/$f.o"; done; }
link() { local out="$O/$1"; shift; clang++ -arch arm64 $SAN -o "$out" "$@" -lz -lexpat -Wl,-dead_strip; }

BACKEND=(mfv9_shader mfv9_job mfv9_device mfv9_present air2mali v3d_device iokit mfws pan_blend offline)
GPU=(nir_exec soft_gpu iokit_host g77_jm g77_service)
backend() {
  local f
  for f in shader job device present; do cc mfv9_$f "$G/mfv9_$f.c" $SAN $WARN; done
  cc air2mali "$G/air2mali.c" $SAN $WARN -Wno-unused-function
  # buffers and statistics are the V3D device's; its two functions for the chip itself are ours
  cc v3d_device "$MM/v3d/mfv3d_device.c" $SAN -w -Dmf_device_init=mf_v3d_device_init -Dmf_device_finish=mf_v3d_device_finish
  cc iokit "$MM/v3d/mfv3d_iokit.c" $SAN -w
  cc offline "$MM/v3d/mfv3d_offline.c" $SAN -w
  cc mfws "$MM/compositor/mfws.c" $SAN -w
  cc pan_blend "$M/src/panfrost/lib/pan_blend.c" -w
  cc nir_exec "$T/nir_exec.c" $SAN -Wall -Wno-gnu-variable-sized-type-not-at-end -O2
  for f in "$T"/soft_gpu.cpp "$T"/iokit_host.cpp "$K"/g77_jm.cpp "$K"/g77_service.cpp; do cxx "$(basename "$f" .cpp)" "$f"; done
}
[ $# -gt 0 ] || set -- desc jm compositor frame
done_backend=
for t; do
  case $t in
  desc) cc desc_test "$T/desc_test.c" -w; SAN= link desc $(objects desc_test) "${LIBS[@]}" ;;
  jm) cxx g77_jm "$K/g77_jm.cpp"; cxx jm_test "$T/jm_test.cpp"; link jm $(objects g77_jm jm_test) ;;
  compositor | frame)
    [ -n "$done_backend" ] || backend; done_backend=1
    if [ $t = frame ]; then s="$T/frame.c"; else s="$ROOT/tests/graphics/test_mfws.c"; fi
    cc "test_$t" "$s" $SAN -w -I"$ROOT/tests/graphics"
    link $t $(objects "test_$t" "${BACKEND[@]}" "${GPU[@]}") "${LIBS[@]}" -framework IOKit -framework CoreFoundation ;;
  *) echo "no test $t" >&2; exit 2 ;;
  esac
done
