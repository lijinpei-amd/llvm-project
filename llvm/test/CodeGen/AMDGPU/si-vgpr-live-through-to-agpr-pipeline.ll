; RUN: llc -mtriple=amdgpu9.50-amd-amdhsa -stop-before=machine-scheduler < %s | FileCheck %s --check-prefix=OFF
; RUN: llc -mtriple=amdgpu9.42-amd-amdhsa -amdgpu-vgpr-live-through-to-agpr -stop-before=machine-scheduler < %s | FileCheck %s --check-prefix=OFF
; RUN: llc -mtriple=amdgpu9.50-amd-amdhsa -amdgpu-vgpr-live-through-to-agpr -stop-before=machine-scheduler < %s | FileCheck %s --check-prefix=ON
; RUN: llc -mtriple=amdgpu9.50-amd-amdhsa -enable-new-pm -amdgpu-vgpr-live-through-to-agpr -stop-before=machine-scheduler < %s | FileCheck %s --check-prefix=ON
; RUN: llc -mtriple=amdgpu9.50-amd-amdhsa -amdgpu-vgpr-live-through-to-agpr < %s | FileCheck %s --check-prefix=ASM
; RUN: llc -mtriple=amdgpu9.50-amd-amdhsa -amdgpu-vgpr-live-through-to-agpr -debug-pass=Structure -o /dev/null < %s 2>&1 | FileCheck %s --check-prefix=PASSES
; RUN: llc -mtriple=amdgpu9.50-amd-amdhsa -amdgpu-vgpr-live-through-to-agpr -amdgpu-use-ssa-machine-scheduler -debug-pass=Structure -o /dev/null < %s 2>&1 | FileCheck %s --check-prefix=SSA
; RUN: llc -mtriple=amdgpu9.50-amd-amdhsa -amdgpu-vgpr-live-through-to-agpr -enable-new-pm -amdgpu-use-ssa-machine-scheduler -print-pipeline-passes < %s | FileCheck %s --check-prefix=SSA

; OFF-NOT: agpr_32

; ON-LABEL: name: live_through
; ON:       [[A:%[0-9]+]]:agpr_32 = COPY %{{[0-9]+}}
; ON:       bb.1.loop:
; ON-NOT:   agpr_32
; ON:       bb.2.exit:
; ON:       %{{[0-9]+}}:vgpr_32(i32) = COPY [[A]]

; ASM-LABEL: live_through:
; ASM:       v_accvgpr_write_b32 [[A:a[0-9]+]], v{{[0-9]+}}
; ASM:       .LBB0_1:
; ASM-NOT:   v_accvgpr
; ASM:       s_cbranch_scc
; ASM:       v_accvgpr_read_b32 v{{[0-9]+}}, [[A]]

; PASSES:      Register Coalescer
; PASSES-NEXT: SI VGPR Live-Through To AGPR
; PASSES-NEXT: Rename Disconnected Subregister Components
; PASSES:      Machine Instruction Scheduler

; SSA-NOT: {{SI VGPR Live-Through To AGPR|si-vgpr-live-through-to-agpr}}

define amdgpu_kernel void @live_through(ptr addrspace(1) %p, ptr addrspace(3) %l, i32 %n) {
entry:
  %id = call i32 @llvm.amdgcn.workitem.id.x()
  %v = mul i32 %id, %n
  %init = load volatile i32, ptr addrspace(3) %l
  br label %loop

loop:
  %i = phi i32 [ 0, %entry ], [ %i.next, %loop ]
  %x = phi i32 [ %init, %entry ], [ %x.next, %loop ]
  %y = load volatile i32, ptr addrspace(3) %l
  %x.next = xor i32 %x, %y
  %i.next = add i32 %i, 1
  %c = icmp eq i32 %i.next, %n
  br i1 %c, label %exit, label %loop

exit:
  %r = add i32 %x.next, %v
  store i32 %r, ptr addrspace(1) %p
  ret void
}
