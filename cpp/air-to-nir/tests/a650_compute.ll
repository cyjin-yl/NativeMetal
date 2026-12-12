; SPDX-License-Identifier: MIT
; Hand-authored AIR test input. No Apple shader or device dump is used.
; a650_compute: out[gid.x] = gid.x * 3 + 7
; a650_half_fma: out[gid.x] = fma(input[gid.x], half(2), half(1))
; a650_subgroup: out[gid.x] = simd_shuffle_xor(gid.x, 1) + simdgroup_size
; a650_unsupported deliberately names an unsupported AIR intrinsic.
target datalayout = "e-p:64:64-p1:64:64-p2:64:64-p3:32:32-i64:64-n8:16:32:64"
target triple = "air64-apple-macosx15.0.0"

define void @a650_compute(i32 addrspace(1)* %out, <3 x i32> %gid) {
entry:
  %x = extractelement <3 x i32> %gid, i32 0
  %mul = mul i32 %x, 3
  %value = add i32 %mul, 7
  %dst = getelementptr i32, i32 addrspace(1)* %out, i32 %x
  store i32 %value, i32 addrspace(1)* %dst, align 4
  ret void
}

declare half @air.fma.f16(half, half, half)
define void @a650_half_fma(half addrspace(1)* %out, half addrspace(1)* %input, <3 x i32> %gid) {
entry:
  %x = extractelement <3 x i32> %gid, i32 0
  %src = getelementptr half, half addrspace(1)* %input, i32 %x
  %value = load half, half addrspace(1)* %src, align 2
  %result = call half @air.fma.f16(half %value, half 0xH4000, half 0xH3C00)
  %dst = getelementptr half, half addrspace(1)* %out, i32 %x
  store half %result, half addrspace(1)* %dst, align 2
  ret void
}

declare i32 @air.simd_shuffle_xor.i32(i32, i32)
declare i32 @air.get_simdgroup_size.i32()
define void @a650_subgroup(i32 addrspace(1)* %out, <3 x i32> %gid) {
entry:
  %x = extractelement <3 x i32> %gid, i32 0
  %other = call i32 @air.simd_shuffle_xor.i32(i32 %x, i32 1)
  %width = call i32 @air.get_simdgroup_size.i32()
  %value = add i32 %other, %width
  %dst = getelementptr i32, i32 addrspace(1)* %out, i32 %x
  store i32 %value, i32 addrspace(1)* %dst, align 4
  ret void
}

declare i32 @air.nativemetal_test_unsupported.i32(i32)
define void @a650_unsupported(i32 addrspace(1)* %out, <3 x i32> %gid) {
entry:
  %x = extractelement <3 x i32> %gid, i32 0
  %value = call i32 @air.nativemetal_test_unsupported.i32(i32 %x)
  store i32 %value, i32 addrspace(1)* %out, align 4
  ret void
}

!air.version = !{!0}
!air.kernel = !{!1, !2, !3, !13}
!0 = !{i32 2, i32 9, i32 0}
!1 = !{void (i32 addrspace(1)*, <3 x i32>)* @a650_compute, !4, !5, !12}
!2 = !{void (half addrspace(1)*, half addrspace(1)*, <3 x i32>)* @a650_half_fma, !4, !6, !12}
!3 = !{void (i32 addrspace(1)*, <3 x i32>)* @a650_unsupported, !4, !5, !12}
!4 = !{}
!5 = !{!7, !8}
!6 = !{!9, !10, !11}
!7 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!8 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"gid"}
!9 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.write", !"air.address_space", i32 1, !"air.arg_type_size", i32 2, !"air.arg_type_align_size", i32 2, !"air.arg_type_name", !"half", !"air.arg_name", !"out"}
!10 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 2, !"air.arg_type_align_size", i32 2, !"air.arg_type_name", !"half", !"air.arg_name", !"input"}
!11 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"gid"}
!12 = !{!"air.reqd_workgroup_size", i32 64, i32 1, i32 1}
!13 = !{void (i32 addrspace(1)*, <3 x i32>)* @a650_subgroup, !4, !5, !12}
