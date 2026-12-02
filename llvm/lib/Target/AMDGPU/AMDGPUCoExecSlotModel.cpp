//===- AMDGPUCoExecSlotModel.cpp - Co-execution slot model ----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
/// \file
/// Slot model that applies GCNHazardRecognizer's pre-RA co-execution rules.
//
//===----------------------------------------------------------------------===//

#include "AMDGPUCoExecSlotModel.h"
#include "GCNSubtarget.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include <algorithm>
#include <optional>

using namespace llvm;
using namespace llvm::AMDGPU;

/// The recognizer's co-execution state in scheduler mode.
struct CoExecSlotModel::State {
  CoExecInfo Info;
  std::optional<unsigned> Stage;
  unsigned UntilTRANS = 0;
  unsigned UntilVALU = 0;

  /// Mirrors GCNHazardRecognizer::schedulerAdvanceCycle.
  void advance() {
    if (UntilTRANS)
      --UntilTRANS;
    if (UntilVALU)
      --UntilVALU;
    if (Stage) {
      unsigned Next = *Stage + 1;
      if (Next >= Info.TotalWindow)
        Stage.reset();
      else
        Stage = Next;
    }
  }
};

bool AMDGPU::isCopyFamily(const MachineInstr &MI) {
  return MI.isCopyLike() || MI.isRegSequence() || MI.isInsertSubreg() ||
         MI.isExtractSubreg();
}

CoExecSlotModel::CoExecSlotModel(const GCNSubtarget &ST,
                                 const MachineRegisterInfo &MRI)
    : TII(*ST.getInstrInfo()), TRI(*ST.getRegisterInfo()), MRI(MRI) {}

bool CoExecSlotModel::takesSlot(const SUnit &SU) const {
  const MachineInstr &MI = *SU.getInstr();
  if (MI.isMetaInstruction())
    return false;
  return !isCopyFamily(MI) || MI.getOperand(0).getReg().isPhysical();
}

InstructionFlavor CoExecSlotModel::getFlavor(const MachineInstr &MI) const {
  if (isCopyFamily(MI)) {
    Register Dst = MI.getOperand(0).getReg();
    if (Dst.isPhysical()) {
      if (TRI.isSGPRReg(MRI, Dst))
        return InstructionFlavor::SALU;
      if (TRI.isVectorRegister(MRI, Dst))
        return InstructionFlavor::SingleCycleVALU;
    }
  }
  return classifyFlavor(MI, TII);
}

// Mirrors the four co-execution checks of getHazardWaitStates.
unsigned CoExecSlotModel::getStall(const State &St,
                                   const MachineInstr &MI) const {
  CoExecMaskT Mask = getCoExecMask(getFlavor(MI));
  bool IsVALU = SIInstrInfo::isVALU(MI, /*AllowLDSDMA=*/true);
  bool IsWMMA = SIInstrInfo::isWMMA(MI) || SIInstrInfo::isSWMMAC(MI);
  bool IsTRANS = SIInstrInfo::isTRANS(MI);
  unsigned W = 0;
  if (St.Stage)
    W = St.Info.getStallCycles(Mask, *St.Stage);
  if (St.UntilTRANS &&
      (IsTRANS || (IsVALU && !IsWMMA && TII.getRepeatRate(MI) > 1)))
    W = std::max(W, St.UntilTRANS);
  if (St.UntilVALU && (IsVALU || IsWMMA || IsTRANS))
    W = std::max(W, St.UntilVALU);
  if (St.Stage && St.UntilTRANS && IsVALU && !SIInstrInfo::isLDSDMA(MI))
    W = std::max(W, St.UntilTRANS + St.Info.getStallCycles(
                                        Mask, *St.Stage + St.UntilTRANS));
  return W;
}

// Mirrors schedulerEmitInstruction.
void CoExecSlotModel::emit(State &St, const MachineInstr &MI) const {
  bool IsAnchor = SIInstrInfo::isWMMA(MI) || SIInstrInfo::isSWMMAC(MI) ||
                  SIInstrInfo::isMFMA(MI);
  bool IsTRANS = SIInstrInfo::isTRANS(MI);
  if (IsAnchor) {
    St.Info = getCoExecInfo(MI, TII);
    St.Stage = 0;
  }
  if (IsTRANS)
    St.UntilTRANS = 2;
  if (SIInstrInfo::isVALU(MI, /*AllowLDSDMA=*/true) && !IsAnchor && !IsTRANS) {
    unsigned RepeatRate = TII.getRepeatRate(MI);
    if (RepeatRate > 1)
      St.UntilVALU = RepeatRate;
  }
}

bool CoExecSlotModel::canPlace(const SUnit &SU, int Cycle,
                               const InsertionSchedule &S) const {
  if (!takesSlot(SU))
    return true;
  // No shadow reaches further than maxShadow(), so the window starts clean.
  State St;
  int Shadow = maxShadow();
  for (int C = Cycle - Shadow; C <= Cycle + Shadow; ++C) {
    const SUnit *Op = S.getSlot(C);
    if (C == Cycle)
      Op = &SU;
    else if (Op == &SU)
      Op = nullptr;
    if (Op) {
      const MachineInstr &MI = *Op->getInstr();
      if (C >= Cycle && getStall(St, MI))
        return false;
      emit(St, MI);
    }
    St.advance();
  }
  return true;
}
