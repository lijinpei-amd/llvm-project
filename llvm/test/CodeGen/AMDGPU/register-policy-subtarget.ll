; RUN: not llc -mcpu=gfx908 -amdgpu-register-policy=%S/Inputs/register-policy-vgpr.yaml %s -o /dev/null 2>&1 | FileCheck %s
; CHECK: AMDGPU register policy: MFMA form has no encoding on this GPU:

target triple = "amdgcn-amd-amdhsa"
declare <4 x float> @llvm.amdgcn.mfma.f32.16x16x4f32(float, float, <4 x float>, i32, i32, i32)
define amdgpu_kernel void @test(ptr addrspace(1) %out, float %a, float %b, <4 x float> %c) !dbg !4 {
 %d = call <4 x float> @llvm.amdgcn.mfma.f32.16x16x4f32(float %a, float %b, <4 x float> %c, i32 0, i32 0, i32 0), !dbg !5
 store <4 x float> %d, ptr addrspace(1) %out, align 16
 ret void
}
!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!3}
!0 = distinct !DICompileUnit(language: DW_LANG_Python, file: !1, producer: "test", isOptimized: true, runtimeVersion: 0, emissionKind: FullDebug)
!1 = !DIFile(filename: "kernel.py", directory: "/test")
!2 = !DISubroutineType(types: !{})
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "test", scope: !1, file: !1, line: 1, type: !2, scopeLine: 1, spFlags: DISPFlagDefinition, unit: !0)
!5 = !DILocation(line: 10, column: 1, scope: !4)
