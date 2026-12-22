; RUN: opt -aa-pipeline=basic-aa -passes=aa-eval -print-all-alias-modref-info -disable-output %s 2>&1 | FileCheck %s

target datalayout = "e-p:32:32"

define void @disjoint_slots(ptr %base, i32 %load_lane, i32 %store_lane, i1 %done) {
; CHECK-LABEL: Function: disjoint_slots:
; CHECK-NEXT:    MayAlias: i32* %load_ptr, i128* %store_ptr
entry:
  %load_offset = and i32 %load_lane, 15
  %store_offset = and i32 %store_lane, 7
  br label %loop

loop:
  %current = phi i32 [ 0, %entry ], [ %next, %loop ]
  %next = xor i32 %current, 1
  %current_bytes = mul nuw nsw i32 %current, 64
  %next_bytes = mul i32 %next, 64
  %load_slot = getelementptr i8, ptr %base, i32 %current_bytes
  %store_slot = getelementptr i8, ptr %base, i32 %next_bytes
  %load_ptr = getelementptr i8, ptr %load_slot, i32 %load_offset
  %store_ptr = getelementptr i8, ptr %store_slot, i32 %store_offset
  store i128 0, ptr %store_ptr, align 1
  load i32, ptr %load_ptr, align 1
  br i1 %done, label %exit, label %loop

exit:
  ret void
}

define void @crosses_slot_boundary(ptr %base, i32 %current) {
; CHECK-LABEL: Function: crosses_slot_boundary:
; CHECK-NEXT:    MayAlias: i64* %load_ptr, i128* %store_ptr
  %next = xor i32 %current, 1
  %current_slot = getelementptr i512, ptr %base, i32 %current
  %store_ptr = getelementptr i512, ptr %base, i32 %next
  %load_ptr = getelementptr i8, ptr %current_slot, i32 60
  store i128 0, ptr %store_ptr, align 1
  load i64, ptr %load_ptr, align 1
  ret void
}

define void @cross_iteration(ptr %base, ptr noalias %initial, i1 %done) {
; CHECK-LABEL: Function: cross_iteration:
; CHECK-NEXT:    MayAlias: i32* %load_ptr, i128* %prev_ptr
entry:
  br label %loop

loop:
  %current = phi i32 [ 0, %entry ], [ %next, %loop ]
  %prev_ptr = phi ptr [ %initial, %entry ], [ %next_ptr, %loop ]
  %next = xor i32 %current, 1
  %load_ptr = getelementptr i512, ptr %base, i32 %current
  %next_ptr = getelementptr i512, ptr %base, i32 %next
  store i128 0, ptr %prev_ptr, align 1
  load i32, ptr %load_ptr, align 1
  br i1 %done, label %exit, label %loop

exit:
  ret void
}
