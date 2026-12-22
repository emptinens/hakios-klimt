; (one function a module, as Metal's libraries have them: its other half is scene_vertex.ll)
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

declare float @air.fast_sin.f32(float) local_unnamed_addr
declare <3 x float> @air.fast_sin.v3f32(<3 x float>) local_unnamed_addr

define <4 x float> @scene_fragment(<4 x float> %p, <4 x float> %c) local_unnamed_addr {
  %x = extractelement <4 x float> %c, i64 0
  %y = extractelement <4 x float> %c, i64 1
  %t = extractelement <4 x float> %c, i64 2
  %k = extractelement <4 x float> %c, i64 3
  %x6 = fmul fast float %x, 6.0
  %s1 = fadd fast float %x6, %t
  %w1 = tail call fast float @air.fast_sin.f32(float %s1)
  %y7 = fmul fast float %y, 7.0
  %t13 = fmul fast float %t, 1.25
  %s2 = fsub fast float %y7, %t13
  %w2 = tail call fast float @air.fast_sin.f32(float %s2)
  %xy = fadd fast float %x, %y
  %xy5 = fmul fast float %xy, 5.0
  %t7 = fmul fast float %t, 0.75
  %s3 = fadd fast float %xy5, %t7
  %w3 = tail call fast float @air.fast_sin.f32(float %s3)
  %w12 = fadd fast float %w1, %w2
  %w = fadd fast float %w12, %w3
  %v1 = insertelement <3 x float> undef, float %w, i64 0
  %v = shufflevector <3 x float> %v1, <3 x float> undef, <3 x i32> zeroinitializer
  %q = fadd fast <3 x float> %v, <float 0.0, float 2.0, float 4.0>
  %s = tail call fast <3 x float> @air.fast_sin.v3f32(<3 x float> %q)
  %m = fmul fast <3 x float> %s, <float 0.15625, float 0.15625, float 0.15625>
  %pat = fadd fast <3 x float> %m, <float 0.1875, float 0.1875, float 0.1875>
  %pattern = shufflevector <3 x float> %pat, <3 x float> <float 1.0, float 1.0, float 1.0>, <4 x i32> <i32 0, i32 1, i32 2, i32 3>
  %cube = insertelement <4 x float> %c, float 1.0, i64 3
  %is = fcmp fast ogt float %k, 0.5
  %out = select i1 %is, <4 x float> %cube, <4 x float> %pattern
  ret <4 x float> %out
}

!llvm.module.flags = !{!0}
!air.version = !{!1}
!air.language_version = !{!2}
!0 = !{i32 1, !"wchar_size", i32 4}
!1 = !{i32 2, i32 5, i32 0}
!2 = !{!"Metal", i32 3, i32 0, i32 0}
!air.fragment = !{!10}
!10 = !{ptr @scene_fragment, !11, !13}
!11 = !{!12}
!12 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"out"}
!13 = !{!14, !15}
!14 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"p", !"air.arg_unused"}
!15 = !{i32 1, !"air.fragment_input", !"generated(1cDv4_f)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"c"}
