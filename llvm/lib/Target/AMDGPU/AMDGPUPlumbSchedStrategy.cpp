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
#include "AMDGPUCoExecSlotModel.h"
#include "AMDGPUIGroupLP.h"
#include "AMDGPUInsertionSchedule.h"
#include "GCNHazardRecognizer.h"
#include "GCNSubtarget.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/raw_ostream.h"

using namespace llvm;
using namespace llvm::AMDGPU;

#define DEBUG_TYPE "amdgpu-plumb-sched"

static cl::opt<bool> VerifySchedule(
    "amdgpu-plumb-sched-verify", cl::Hidden, cl::init(false),
    cl::desc("Replay each plumb cycle table through GCNHazardRecognizer"));

AMDGPUPlumbSchedStrategy::AMDGPUPlumbSchedStrategy(const MachineSchedContext *C)
    : GCNSchedStrategy(C) {
  SchedStages.push_back(GCNSchedStageID::OccInitialSchedule);
}

void AMDGPUPlumbSchedStrategy::initialize(ScheduleDAGMI *DAG) {
  GCNSchedStrategy::initialize(DAG);
  computeOrder();
}

// Replays the cycle table through the pre-RA hazard recognizer.
static void verifySchedule(const MachineFunction &MF, ArrayRef<SUnit> SUnits,
                           const InsertionSchedule &S, ArrayRef<unsigned> Order,
                           function_ref<std::string(const SUnit &)> Label) {
  GCNHazardRecognizer HR(MF, GCNHazardRecognizer::OperatingMode::PreRA);
  int First = *S.getCycle(SUnits[Order.front()]);
  int Cur = First;
  for (unsigned N : Order) {
    for (int C = *S.getCycle(SUnits[N]); Cur < C; ++Cur)
      HR.AdvanceCycle();
    MachineInstr *MI = SUnits[N].getInstr();
    // The recognizer classifies COPY-family ops as control ops.
    if (MI->isMetaInstruction() || isCopyFamily(*MI))
      continue;
    if (unsigned W = HR.getHazardWaitStates(MI)) {
      S.print(errs(), Label);
      std::string Str;
      raw_string_ostream OS(Str);
      MI->print(OS, /*IsStandalone=*/true, /*SkipOpers=*/false,
                /*SkipDebugLoc=*/false, /*AddNewLine=*/false);
      reportFatalInternalError(
          "amdgpu-plumb-sched-verify: hazard recognizer stalls " + Twine(W) +
          " at cycle " + Twine(Cur - First) + ": " + Str);
    }
    HR.EmitInstruction(MI);
  }
}

void AMDGPUPlumbSchedStrategy::computeOrder() {
  Order.clear();
  NextIdx = 0;
  if (DAG->SUnits.size() < 2) {
    for (SUnit &SU : DAG->SUnits)
      Order.push_back(&SU);
    return;
  }

  CoExecSlotModel Model(MF->getSubtarget<GCNSubtarget>(), MF->getRegInfo());
  InsertionSchedule S(DAG->SUnits, Model);
  for (const SUnit &SU : DAG->SUnits)
    S.place(SU);
  std::vector<unsigned> Nums = S.getOrder();
  for (unsigned N : Nums)
    Order.push_back(&DAG->SUnits[N]);

  auto Label = [&](const SUnit &SU) {
    std::string L = getFlavorName(Model.getFlavor(*SU.getInstr())).str();
    if (!Model.takesSlot(SU))
      L += " (free)";
    return L;
  };
  LLVM_DEBUG(S.print(dbgs(), Label));
  if (VerifySchedule)
    verifySchedule(*MF, DAG->SUnits, S, Nums, Label);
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
