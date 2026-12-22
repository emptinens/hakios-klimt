; What Shaders.app asks the GPU first (written by hand: no Metal compiler here):
;
;     kernel void selftest(texture2d<float, read> in [[texture(0)]], texture2d<float, write> out [[texture(1)]],
;                          device uint *n [[buffer(0)]], threadgroup float4 *mine [[threadgroup(0)]],
;                          uint2 at [[thread_position_in_grid]], uint i [[thread_index_in_threadgroup]]) {
;         mine[i] = in.read(at);
;         threadgroup_barrier(mem_flags::mem_threadgroup);
;         out.write(mine[i ^ 1], at);              // the neighbour's: threads of a group see each other's memory
;         n[at.y * 70 + at.x] = at.y * 1000 + at.x + 1; }
source_filename = "selftest"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.0.0"


declare { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x i32>, <2 x i32>, i32, i32) local_unnamed_addr
declare void @air.write_texture_2d.v4f32(ptr addrspace(1), <2 x i32>, <4 x float>, i32, i32) local_unnamed_addr
declare void @air.wg.barrier(i32, i32, i32) local_unnamed_addr

define void @selftest(ptr addrspace(1) %in, ptr addrspace(1) %out, ptr addrspace(1) %n, ptr addrspace(3) %mine, <2 x i32> %at, i32 %i) local_unnamed_addr {
  %r = call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %in, ptr addrspace(2) null, <2 x i32> %at, <2 x i32> zeroinitializer, i32 0, i32 0)
  %c = extractvalue { <4 x float>, i8 } %r, 0
  %i64 = zext i32 %i to i64
  %p = getelementptr inbounds <4 x float>, ptr addrspace(3) %mine, i64 %i64
  store <4 x float> %c, ptr addrspace(3) %p, align 16
  call void @air.wg.barrier(i32 2, i32 1, i32 1)
  %j = xor i32 %i, 1
  %j64 = zext i32 %j to i64
  %q = getelementptr inbounds <4 x float>, ptr addrspace(3) %mine, i64 %j64
  %d = load <4 x float>, ptr addrspace(3) %q, align 16
  call void @air.write_texture_2d.v4f32(ptr addrspace(1) %out, <2 x i32> %at, <4 x float> %d, i32 0, i32 2)
  %x = extractelement <2 x i32> %at, i64 0
  %y = extractelement <2 x i32> %at, i64 1
  %row = mul i32 %y, 70
  %k = add i32 %row, %x
  %k64 = zext i32 %k to i64
  %b = getelementptr inbounds i32, ptr addrspace(1) %n, i64 %k64
  %y1000 = mul i32 %y, 1000
  %v0 = add i32 %y1000, %x
  %v = add i32 %v0, 1
  store i32 %v, ptr addrspace(1) %b, align 4
  ret void
}

!llvm.module.flags = !{!0}
!air.version = !{!1}
!air.language_version = !{!2}
!0 = !{i32 1, !"wchar_size", i32 4}
!1 = !{i32 2, i32 5, i32 0}
!2 = !{!"Metal", i32 3, i32 0, i32 0}
!air.kernel = !{!10}
!10 = !{ptr @selftest, !11, !12}
!11 = !{}
!12 = !{!13, !14, !15, !16, !17, !18}
!13 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<float, read>", !"air.arg_name", !"in"}
!14 = !{i32 1, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<float, write>", !"air.arg_name", !"out"}
!15 = !{i32 2, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"n"}
!16 = !{i32 3, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 3, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"mine"}
!17 = !{i32 4, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"at"}
!18 = !{i32 5, !"air.thread_index_in_threadgroup", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
