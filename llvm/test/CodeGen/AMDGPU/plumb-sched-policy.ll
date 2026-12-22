; REQUIRES: asserts
; RUN: llc -mtriple=amdgpu9.50 -misched=gcn-plumb -debug-only=machine-scheduler -filetype=null %s 2>&1 \
; RUN:   | FileCheck %s --check-prefixes=COMMON,PLUMB,ATTR
; RUN: llc -mtriple=amdgpu9.50 -amdgpu-sched-strategy=plumb -misched-prera-direction=bottomup \
; RUN:   -debug-only=machine-scheduler -filetype=null %s 2>&1 | FileCheck %s --check-prefixes=COMMON,PLUMB,ATTR
; RUN: llc -mtriple=amdgpu9.50 -debug-only=machine-scheduler -filetype=null %s 2>&1 \
; RUN:   | FileCheck %s --check-prefixes=COMMON,DEFAULT,ATTR
; RUN: llc -mtriple=amdgpu9.50 -misched=gcn-max-ilp -amdgpu-sched-strategy=plumb \
; RUN:   -debug-only=machine-scheduler -filetype=null %s 2>&1 | FileCheck %s --check-prefixes=COMMON,DEFAULT,OVERRIDE

; COMMON-LABEL: Before MISched:
; COMMON-NEXT:  # Machine code for function default_sched:
; DEFAULT: GenericScheduler RegionPolicy: {{.*}}OnlyTopDown=0 OnlyBottomUp=0
; DEFAULT: ScheduleDAGMI::schedule starting
; PLUMB: GenericScheduler RegionPolicy: {{.*}}OnlyTopDown=1 OnlyBottomUp=0
; PLUMB: AMDGPU nop postRA scheduler selected for default_sched
; PLUMB-NOT: ScheduleDAGMI::schedule starting
define amdgpu_kernel void @default_sched(ptr addrspace(1) %out, i32 %x) {
  %y = add i32 %x, 1
  store i32 %y, ptr addrspace(1) %out
  ret void
}

; COMMON-LABEL: Before MISched:
; COMMON-NEXT:  # Machine code for function plumb_sched:
; ATTR: GenericScheduler RegionPolicy: {{.*}}OnlyTopDown=1 OnlyBottomUp=0
; ATTR: AMDGPU nop postRA scheduler selected for plumb_sched
; ATTR-NOT: ScheduleDAGMI::schedule starting
; OVERRIDE: GenericScheduler RegionPolicy: {{.*}}OnlyTopDown=0 OnlyBottomUp=0
; OVERRIDE: ScheduleDAGMI::schedule starting
define amdgpu_kernel void @plumb_sched(ptr addrspace(1) %out, i32 %x) #0 {
  %y = add i32 %x, 1
  store i32 %y, ptr addrspace(1) %out
  ret void
}

attributes #0 = { "amdgpu-sched-strategy"="plumb" }
