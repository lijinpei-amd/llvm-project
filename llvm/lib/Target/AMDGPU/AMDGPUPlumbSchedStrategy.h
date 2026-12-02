//===- AMDGPUPlumbSchedStrategy.h - Plumb Scheduling Strategy ---*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
/// \file
/// Insertion-based pre-RA scheduling strategy for AMDGPU.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIB_TARGET_AMDGPU_AMDGPUPLUMBSCHEDSTRATEGY_H
#define LLVM_LIB_TARGET_AMDGPU_AMDGPUPLUMBSCHEDSTRATEGY_H

#include "GCNSchedStrategy.h"
#include <vector>

namespace llvm {

class GCNSubtarget;
class SIInstrInfo;

class AMDGPUPlumbSchedStrategy final : public GCNSchedStrategy {
public:
  explicit AMDGPUPlumbSchedStrategy(const MachineSchedContext *C);

  void initialize(ScheduleDAGMI *DAG) override;
  SUnit *pickNode(bool &IsTopNode) override;

private:
  void computeOrder();

  std::vector<SUnit *> Order;
  unsigned NextIdx = 0;
};

/// Splits SUnits into four placement phases: matrix ops, their direct data
/// neighbours, VMEM loads and LDS DMA ops plus their strong predecessors, and
/// the rest. Each SUnit is in exactly one phase, in ascending NodeNum.
SmallVector<SmallVector<SUnit *>, 4>
buildPlacementPlan(MutableArrayRef<SUnit> SUnits, const SIInstrInfo &TII);

ScheduleDAGInstrs *createGCNPlumbMachineScheduler(MachineSchedContext *C);

bool isPlumbSchedSupported(const GCNSubtarget &ST);

} // namespace llvm

#endif // LLVM_LIB_TARGET_AMDGPU_AMDGPUPLUMBSCHEDSTRATEGY_H
