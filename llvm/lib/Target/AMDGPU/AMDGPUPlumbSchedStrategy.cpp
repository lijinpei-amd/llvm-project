//===- AMDGPUPlumbSchedStrategy.cpp - Plumb Scheduling Strategy -----------===//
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

#include "AMDGPUPlumbSchedStrategy.h"
#include "AMDGPUBarrierLatency.h"
#include "AMDGPUIGroupLP.h"
#include "GCNSubtarget.h"
#include "llvm/Support/Debug.h"

using namespace llvm;

#define DEBUG_TYPE "amdgpu-plumb-sched"

AMDGPUPlumbSchedStrategy::AMDGPUPlumbSchedStrategy(const MachineSchedContext *C)
    : GCNSchedStrategy(C) {
  SchedStages.push_back(GCNSchedStageID::OccInitialSchedule);
}

void AMDGPUPlumbSchedStrategy::initialize(ScheduleDAGMI *DAG) {
  GCNSchedStrategy::initialize(DAG);
  computeOrder();
}

void AMDGPUPlumbSchedStrategy::computeOrder() {
  Order.clear();
  NextIdx = 0;
  for (SUnit &SU : DAG->SUnits)
    Order.push_back(&SU);
}

SUnit *AMDGPUPlumbSchedStrategy::pickNode(bool &IsTopNode) {
  if (NextIdx >= Order.size())
    return nullptr;
  SUnit *SU = Order[NextIdx++];
  IsTopNode = true;
  // Drop the node from both ready queues so it is not picked twice.
  if (SU->isTopReady())
    Top.removeReady(SU);
  if (SU->isBottomReady())
    Bot.removeReady(SU);
  return SU;
}

bool llvm::isPlumbSchedSupported(const GCNSubtarget &ST) {
  return ST.hasGFX950Insts() || ST.hasGFX1250Insts();
}

ScheduleDAGInstrs *
llvm::createGCNPlumbMachineScheduler(MachineSchedContext *C) {
  LLVM_DEBUG(dbgs() << "AMDGPU plumb preRA scheduler selected for "
                    << C->MF->getName() << '\n');
  ScheduleDAGMILive *DAG = new GCNScheduleDAGMILive(
      C, std::make_unique<AMDGPUPlumbSchedStrategy>(C));
  DAG->addMutation(createIGroupLPDAGMutation(AMDGPU::SchedulingPhase::Initial));
  DAG->addMutation(createAMDGPUBarrierLatencyDAGMutation(C->MF));
  return DAG;
}
