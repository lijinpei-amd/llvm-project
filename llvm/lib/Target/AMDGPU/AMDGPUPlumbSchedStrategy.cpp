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

static cl::opt<bool> ProgramOrder(
    "amdgpu-plumb-sched-program-order", cl::Hidden, cl::init(false),
    cl::desc("Place SUnits in NodeNum order instead of the placement plan"));

SmallVector<SmallVector<SUnit *>, 4>
llvm::buildPlacementPlan(MutableArrayRef<SUnit> SUnits,
                         const SIInstrInfo &TII) {
  SmallVector<unsigned> Phase(SUnits.size(), 0);
  for (const SUnit &SU : SUnits)
    if (classifyFlavor(*SU.getInstr(), TII) == InstructionFlavor::WMMA)
      Phase[SU.NodeNum] = 1;

  SmallVector<unsigned> Near;
  for (const SUnit &SU : SUnits) {
    if (Phase[SU.NodeNum] != 1)
      continue;
    for (const SDep &D : SU.Preds)
      if (D.getKind() == SDep::Data && !D.getSUnit()->isBoundaryNode())
        Near.push_back(D.getSUnit()->NodeNum);
    for (const SDep &D : SU.Succs)
      if (D.getKind() == SDep::Data && !D.getSUnit()->isBoundaryNode())
        Near.push_back(D.getSUnit()->NodeNum);
  }
  for (unsigned N : Near)
    if (!Phase[N])
      Phase[N] = 2;

  SmallVector<const SUnit *> Worklist;
  BitVector Seen(SUnits.size());
  for (const SUnit &SU : SUnits) {
    InstructionFlavor F = classifyFlavor(*SU.getInstr(), TII);
    if ((F == InstructionFlavor::VMEM && SU.getInstr()->mayLoad()) ||
        F == InstructionFlavor::DMA) {
      Seen.set(SU.NodeNum);
      Worklist.push_back(&SU);
    }
  }
  while (!Worklist.empty()) {
    const SUnit *SU = Worklist.pop_back_val();
    if (!Phase[SU->NodeNum])
      Phase[SU->NodeNum] = 3;
    for (const SDep &D : SU->Preds)
      if (!D.isWeak() && !D.getSUnit()->isBoundaryNode() &&
          !Seen.test(D.getSUnit()->NodeNum)) {
        Seen.set(D.getSUnit()->NodeNum);
        Worklist.push_back(D.getSUnit());
      }
  }

  SmallVector<SmallVector<SUnit *>, 4> Plan(4);
  for (SUnit &SU : SUnits)
    Plan[(Phase[SU.NodeNum] ? Phase[SU.NodeNum] : 4) - 1].push_back(&SU);
  return Plan;
}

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
  if (ProgramOrder) {
    for (const SUnit &SU : DAG->SUnits)
      S.place(SU);
  } else {
    auto Plan = buildPlacementPlan(
        DAG->SUnits, *MF->getSubtarget<GCNSubtarget>().getInstrInfo());
    for (auto [I, Phase] : enumerate(Plan))
      for (const SUnit *SU : Phase)
        S.place(*SU, I + 1);
  }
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
  return ST.hasGFX950Insts() || AMDGPU::isGFX1250(ST);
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
