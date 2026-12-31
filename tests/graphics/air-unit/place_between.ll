; Where x lies between two distances a and b, held to 0 to 1, and smoothstep of it, as fma, division and saturate with the
; flags of Metal's default mode; read back by test_air_values.c. x, a and b from buffer 0, the place and the step into
; buffer 1. @place_from_zero: a is 0 and the compiler knows it.
; SPDX-License-Identifier: MIT
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

define void @place(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load float, ptr addrspace(2) %in, align 4
  %pa = getelementptr inbounds float, ptr addrspace(2) %in, i64 1
  %a = load float, ptr addrspace(2) %pa, align 4
  %pb = getelementptr inbounds float, ptr addrspace(2) %in, i64 2
  %b = load float, ptr addrspace(2) %pb, align 4
  %d = fsub fast float %b, %a
  %scale = fdiv fast float 1.0, %d
  %back = fneg fast float %a
  %offset = fdiv fast float %back, %d
  %at = call fast float @air.fma.f32(float %x, float %scale, float %offset)
  %t = call fast float @air.fast_saturate.f32(float %at)
  store float %t, ptr addrspace(1) %out, align 4
  %tt = fmul fast float %t, %t
  %twice = fmul fast float %t, 2.0
  %rest = fsub fast float 3.0, %twice
  %step = fmul fast float %tt, %rest
  %p1 = getelementptr inbounds float, ptr addrspace(1) %out, i64 1
  store float %step, ptr addrspace(1) %p1, align 4
  ret void
}

define void @place_from_zero(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load float, ptr addrspace(2) %in, align 4
  %pb = getelementptr inbounds float, ptr addrspace(2) %in, i64 2
  %b = load float, ptr addrspace(2) %pb, align 4
  %scale = fdiv fast float 1.0, %b
  %offset = fdiv fast float 0.0, %b
  %at = call fast float @air.fma.f32(float %x, float %scale, float %offset)
  %t = call fast float @air.fast_saturate.f32(float %at)
  store float %t, ptr addrspace(1) %out, align 4
  %tt = fmul fast float %t, %t
  %twice = fmul fast float %t, 2.0
  %rest = fsub fast float 3.0, %twice
  %step = fmul fast float %tt, %rest
  %p1 = getelementptr inbounds float, ptr addrspace(1) %out, i64 1
  store float %step, ptr addrspace(1) %p1, align 4
  ret void
}

declare float @air.fma.f32(float, float, float)
declare float @air.fast_saturate.f32(float)

!air.kernel = !{!10, !15}
!10 = !{ptr @place, !11, !12}
!11 = !{}
!12 = !{!13, !14}
!13 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"in"}
!14 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!15 = !{ptr @place_from_zero, !11, !12}
