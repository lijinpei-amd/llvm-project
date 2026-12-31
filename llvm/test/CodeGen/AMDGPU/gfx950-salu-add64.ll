; RUN: llc -verify-machineinstrs -mtriple=amdgpu9.50-amd-amdhsa -stop-after=machine-scheduler < %s | FileCheck %s --check-prefix=SCHED
; RUN: llc -verify-machineinstrs -mtriple=amdgpu9.50-amd-amdhsa -stop-after=amdgpu-expand-scalar-add64 < %s | FileCheck %s --check-prefix=EXPAND
; RUN: llc -verify-machineinstrs -mtriple=amdgpu9.50-amd-amdhsa < %s | FileCheck %s --check-prefix=PAIR
; RUN: llc -verify-machineinstrs -mtriple=amdgpu9.50-amd-amdhsa -enable-new-pm < %s | FileCheck %s --check-prefix=PAIR
; RUN: llc -verify-machineinstrs -mtriple=amdgpu9.50-amd-amdhsa -O0 < %s | FileCheck %s --check-prefix=PAIR
; RUN: llc -verify-machineinstrs -mtriple=amdgpu9.42-amd-amdhsa -stop-after=machine-scheduler < %s | FileCheck %s --check-prefix=EARLY
; RUN: llc -verify-machineinstrs -mtriple=amdgpu12.00-amd-amdhsa < %s | FileCheck %s --check-prefix=NATIVE

define amdgpu_kernel void @uniform_add(ptr addrspace(1) %out, i64 %a, i64 %b) {
; SCHED-LABEL: name: uniform_add
; SCHED: S_ADD_U64_PSEUDO
; EXPAND-LABEL: name: uniform_add
; EXPAND: S_ADD_U32
; EXPAND-NEXT: S_ADDC_U32
; PAIR-LABEL: uniform_add:
; PAIR: s_add_u32
; PAIR-NEXT: s_addc_u32
; EARLY-LABEL: name: uniform_add
; EARLY-NOT: S_ADD_U64_PSEUDO
; EARLY: S_ADD_U32
; EARLY: S_ADDC_U32
; NATIVE-LABEL: uniform_add:
; NATIVE: s_add_nc_u64
  %sum = add i64 %a, %b
  store i64 %sum, ptr addrspace(1) %out, align 8
  ret void
}

define amdgpu_kernel void @uniform_add_optnone(ptr addrspace(1) %out, i64 %a, i64 %b) noinline optnone {
; PAIR-LABEL: uniform_add_optnone:
; PAIR: s_add_u32
; PAIR-NEXT: s_addc_u32
  %sum = add i64 %a, %b
  store i64 %sum, ptr addrspace(1) %out, align 8
  ret void
}
