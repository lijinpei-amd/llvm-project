; RUN: llc -mtriple=amdgcn-amd-amdhsa -mcpu=gfx950 -amdgpu-l1-hazard=true < %s | FileCheck %s
; RUN: llc -mtriple=amdgcn-amd-amdhsa -mcpu=gfx950 -amdgpu-l1-hazard=true \
; RUN:   -misched-prera-direction=bottomup < %s | FileCheck %s

; The L1 cache capacity hazard recognizer models top-down issue only. The
; bidirectional pre-RA generic scheduler must not attach it to its bottom zone,
; which recedes cycles.

; CHECK-LABEL: l1_hazard_prera_generic:
; CHECK-COUNT-8: global_load_dwordx4
; CHECK: s_endpgm
define amdgpu_kernel void @l1_hazard_prera_generic(ptr addrspace(1) %in, ptr addrspace(1) %out) {
entry:
  %tid = call i32 @llvm.amdgcn.workitem.id.x()
  %p0 = getelementptr <4 x i32>, ptr addrspace(1) %in, i32 %tid
  %p1 = getelementptr <4 x i32>, ptr addrspace(1) %p0, i32 256
  %p2 = getelementptr <4 x i32>, ptr addrspace(1) %p0, i32 512
  %p3 = getelementptr <4 x i32>, ptr addrspace(1) %p0, i32 768
  %p4 = getelementptr <4 x i32>, ptr addrspace(1) %p0, i32 1024
  %p5 = getelementptr <4 x i32>, ptr addrspace(1) %p0, i32 1280
  %p6 = getelementptr <4 x i32>, ptr addrspace(1) %p0, i32 1536
  %p7 = getelementptr <4 x i32>, ptr addrspace(1) %p0, i32 1792
  %v0 = load <4 x i32>, ptr addrspace(1) %p0
  %v1 = load <4 x i32>, ptr addrspace(1) %p1
  %v2 = load <4 x i32>, ptr addrspace(1) %p2
  %v3 = load <4 x i32>, ptr addrspace(1) %p3
  %v4 = load <4 x i32>, ptr addrspace(1) %p4
  %v5 = load <4 x i32>, ptr addrspace(1) %p5
  %v6 = load <4 x i32>, ptr addrspace(1) %p6
  %v7 = load <4 x i32>, ptr addrspace(1) %p7
  %a0 = mul <4 x i32> %v0, %v1
  %a1 = mul <4 x i32> %v2, %v3
  %a2 = mul <4 x i32> %v4, %v5
  %a3 = mul <4 x i32> %v6, %v7
  %b0 = add <4 x i32> %a0, %a1
  %b1 = add <4 x i32> %a2, %a3
  %c = xor <4 x i32> %b0, %b1
  %q = getelementptr <4 x i32>, ptr addrspace(1) %out, i32 %tid
  store <4 x i32> %c, ptr addrspace(1) %q
  ret void
}

declare i32 @llvm.amdgcn.workitem.id.x()
