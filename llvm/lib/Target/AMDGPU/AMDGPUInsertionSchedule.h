//===- AMDGPUInsertionSchedule.h - Insertion scheduling engine --*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
/// \file
/// Places SUnits one at a time, in any order, at any cycle in their range.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIB_TARGET_AMDGPU_AMDGPUINSERTIONSCHEDULE_H
#define LLVM_LIB_TARGET_AMDGPU_AMDGPUINSERTIONSCHEDULE_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/CodeGen/ScheduleDAG.h"
#include <optional>
#include <string>
#include <vector>

namespace llvm {

class raw_ostream;

namespace AMDGPU {

class InsertionSchedule;

/// Target rules for the cycles an SUnit may issue at, under this contract:
/// (a) Only SUnits within maxShadow() cycles, by offset, can make SU illegal.
/// (b) Removing SUnits not after Cycle never makes SU illegal at Cycle.
class SlotModel {
public:
  virtual ~SlotModel() = default;
  /// Whether SU occupies the issue slot of its cycle.
  virtual bool takesSlot(const SUnit &SU) const = 0;
  /// Whether SU may issue at Cycle given S; SU's own entry in S is ignored.
  virtual bool canPlace(const SUnit &SU, int Cycle,
                        const InsertionSchedule &S) const = 0;
  /// The furthest an op's shadow reaches, in cycles.
  virtual unsigned maxShadow() const = 0;
};

/// Cycle table of a region whose SUnits are indexed by NodeNum.
class InsertionSchedule {
public:
  InsertionSchedule(ArrayRef<SUnit> SUnits, const SlotModel &Model);

  /// Places SU at a legal cycle within its range and returns the cycle. A
  /// nonzero Phase is only printed in the debug trace.
  int place(const SUnit &SU, unsigned Phase = 0);
  std::optional<int> getCycle(const SUnit &SU) const {
    return Cycles[SU.NodeNum];
  }
  /// The slot-taking SUnit at Cycle, or nullptr.
  const SUnit *getSlot(int Cycle) const { return Slots.lookup(Cycle); }
  /// Earliest cycle the placed SUnits allow for SU; INT_MIN if unbounded.
  int getEst(const SUnit &SU) const { return Est[SU.NodeNum]; }
  /// Latest cycle the placed SUnits allow for SU; INT_MAX if unbounded.
  int getLst(const SUnit &SU) const { return Lst[SU.NodeNum]; }
  /// NodeNums of all SUnits, sorted by cycle and then topologically.
  std::vector<unsigned> getOrder() const;
  void print(raw_ostream &OS,
             function_ref<std::string(const SUnit &)> Label) const;

private:
  bool isLegal(const SUnit &SU, int Cycle) const;
  int scan(const SUnit &SU, int Start, int Dir) const;
  int openGap(const SUnit &SU, int After);
  bool shift(const BitVector &Block, int Delta);
  bool blockFits(const BitVector &Block);
  void computeRanges();
  std::vector<unsigned> placedInOrder() const;

  ArrayRef<SUnit> SUnits;
  const SlotModel &Model;
  BitVector TakesSlot;
  std::vector<unsigned> TopoOrder;
  std::vector<unsigned> TopoIndex;
  std::vector<std::optional<int>> Cycles;
  DenseMap<int, const SUnit *> Slots;
  std::vector<int> Asap;
  std::vector<int> Est;
  std::vector<int> Lst;
};

} // namespace AMDGPU
} // namespace llvm

#endif // LLVM_LIB_TARGET_AMDGPU_AMDGPUINSERTIONSCHEDULE_H
