; (one function a module, as Metal's libraries have them: its other half is scene_fragment.ll)
; The Metal test application's two shaders as AIR, written by hand (no Metal compiler here); the same as gltest.m's two in GLSL:
;
;     struct V { float4 p [[position]]; float4 c; };
;     vertex V scene_vertex(const device C *corner [[buffer(0)]], uint v [[vertex_id]]) { return { corner[v].at, corner[v].color }; }
;     fragment float4 scene_fragment(V in [[stage_in]]) {
;         float t = in.c.z, w = sin(in.c.x * 6 + t) + sin(in.c.y * 7 - t * 1.3) + sin((in.c.x + in.c.y) * 5 + t * 0.7);
;         float3 pattern = 0.18 + 0.16 * sin(float3(0, 2, 4) + w);
;         return in.c.w > 0.5 ? float4(in.c.rgb, 1) : float4(pattern, 1); }
source_filename = "scene"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.0.0"

define <{ <4 x float>, <4 x float> }> @scene_vertex(ptr addrspace(1) %corner, i32 %v) local_unnamed_addr {
  %w = zext i32 %v to i64
  %pa = getelementptr inbounds [2 x <4 x float>], ptr addrspace(1) %corner, i64 %w, i64 0
  %pc = getelementptr inbounds [2 x <4 x float>], ptr addrspace(1) %corner, i64 %w, i64 1
  %a = load <4 x float>, ptr addrspace(1) %pa, align 16
  %c = load <4 x float>, ptr addrspace(1) %pc, align 16
  %r0 = insertvalue <{ <4 x float>, <4 x float> }> undef, <4 x float> %a, 0
  %r1 = insertvalue <{ <4 x float>, <4 x float> }> %r0, <4 x float> %c, 1
  ret <{ <4 x float>, <4 x float> }> %r1
}

!llvm.module.flags = !{!0}
!air.version = !{!1}
!air.language_version = !{!2}
!0 = !{i32 1, !"wchar_size", i32 4}
!1 = !{i32 2, i32 5, i32 0}
!2 = !{!"Metal", i32 3, i32 0, i32 0}
!air.vertex = !{!3}
!3 = !{ptr @scene_vertex, !4, !7}
!4 = !{!5, !6}
!5 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"p"}
!6 = !{!"air.vertex_output", !"generated(1cDv4_f)", !"air.arg_type_name", !"float4", !"air.arg_name", !"c"}
!7 = !{!8, !9}
!8 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 32, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"C", !"air.arg_name", !"corner"}
!9 = !{i32 1, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"v"}
