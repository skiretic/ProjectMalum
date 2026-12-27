; expected: the quad's corners. The four numbers of a vertex function are uint or ushort; here all are ushort, as in
; Core Animation's and RenderBox's shaders. They used to come in as 32 bits and met 16-bit constants.

source_filename = "ushort_ids"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-darwin16.5.0"

define <4 x float> @ushort_ids(i16 %vid, i16 %iid, i16 %bv, i16 %bi) {
  %right = icmp ult i16 %vid, 2
  %x = select i1 %right, float 1.0, float -1.0
  %sum = add i16 %iid, %bv
  %all = add i16 %sum, %bi
  %top = icmp eq i16 %all, 7
  %y = select i1 %top, float 1.0, float -1.0
  %a = insertelement <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, float %x, i32 0
  %b = insertelement <4 x float> %a, float %y, i32 1
  ret <4 x float> %b
}

!air.vertex = !{!0}
!air.version = !{!8}
!air.language_version = !{!9}
!0 = !{ptr @ushort_ids, !1, !3}
!1 = !{!2}
!2 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!3 = !{!4, !5, !6, !7}
!4 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"ushort", !"air.arg_name", !"vid"}
!5 = !{i32 1, !"air.instance_id", !"air.arg_type_name", !"ushort", !"air.arg_name", !"iid"}
!6 = !{i32 2, !"air.base_vertex", !"air.arg_type_name", !"ushort", !"air.arg_name", !"bv"}
!7 = !{i32 3, !"air.base_instance", !"air.arg_type_name", !"ushort", !"air.arg_name", !"bi"}
!8 = !{i32 2, i32 4, i32 0}
!9 = !{!"Metal", i32 2, i32 4, i32 0}
