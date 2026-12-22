; RUN: opt -aa-pipeline=basic-aa -passes=aa-eval -print-all-alias-modref-info -disable-output %s 2>&1 | FileCheck %s

target triple = "amdgpu9.50-amd-amdhsa"

define void @marked(ptr addrspace(3) %present) {
; CHECK-LABEL: Function: marked:
; CHECK-NEXT:    MayAlias: i32 addrspace(3)* %oob, i32 addrspace(3)* %present
  %oob = inttoptr i32 2147483647 to ptr addrspace(3), !amdgpu.lds.oob !0
  store i32 1, ptr addrspace(3) %oob
  load i32, ptr addrspace(3) %present
  ret void
}

define void @unmarked(ptr addrspace(3) %present) {
; CHECK-LABEL: Function: unmarked:
; CHECK-NEXT:    MayAlias: i32 addrspace(3)* %oob, i32 addrspace(3)* %present
  %oob = inttoptr i32 2147483647 to ptr addrspace(3)
  store i32 1, ptr addrspace(3) %oob
  load i32, ptr addrspace(3) %present
  ret void
}

!0 = !{}
