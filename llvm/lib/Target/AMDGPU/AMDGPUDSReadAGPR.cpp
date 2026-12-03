//===- AMDGPUDSReadAGPR.cpp ----------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "AMDGPUDSReadAGPR.h"
#include "AMDGPU.h"
#include "GCNSubtarget.h"
#include "SIInstrInfo.h"
#include "SIRegisterInfo.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/Support/Debug.h"

using namespace llvm;

#define DEBUG_TYPE "amdgpu-ds-read-agpr"

STATISTIC(NumDSReadAGPR, "DS-read registers constrained to AGPRs");

static bool constrainDSReads(MachineFunction &MF) {
  const GCNSubtarget &ST = MF.getSubtarget<GCNSubtarget>();
  MachineRegisterInfo &MRI = MF.getRegInfo();
  if (!ST.hasGFX90AInsts() || MRI.isReserved(AMDGPU::AGPR0))
    return false;

  const SIRegisterInfo &TRI = *ST.getRegisterInfo();
  const SIInstrInfo &TII = *ST.getInstrInfo();
  bool Changed = false;
  for (unsigned I = 0, E = MRI.getNumVirtRegs(); I != E; ++I) {
    Register Reg = Register::index2VirtReg(I);
    const TargetRegisterClass *RC = MRI.getRegClass(Reg);
    if (!TRI.isVectorSuperClass(RC) || MRI.def_empty(Reg) ||
        MRI.use_nodbg_empty(Reg))
      continue;

    if (!all_of(MRI.def_operands(Reg), [&](const MachineOperand &MO) {
          const MachineInstr &MI = *MO.getParent();
          return TII.isDS(MI) && MI.mayLoad() && !MI.mayStore() &&
                 &MO == TII.getNamedOperand(MI, AMDGPU::OpName::vdst);
        }))
      continue;

    if (!all_of(MRI.use_nodbg_operands(Reg), [&](const MachineOperand &MO) {
          const MachineInstr &MI = *MO.getParent();
          return TII.isMFMA(MI) &&
                 (&MO == TII.getNamedOperand(MI, AMDGPU::OpName::src0) ||
                  &MO == TII.getNamedOperand(MI, AMDGPU::OpName::src1));
        }))
      continue;

    const TargetRegisterClass *AGPRClass =
        TRI.getCommonSubClass(RC, TRI.getEquivalentAGPRClass(RC));
    if (!AGPRClass)
      continue;
    MRI.setRegClass(Reg, AGPRClass);
    LLVM_DEBUG(dbgs() << "Constrain " << printReg(Reg, &TRI) << " from "
                      << TRI.getRegClassName(RC) << " to "
                      << TRI.getRegClassName(AGPRClass) << '\n');
    ++NumDSReadAGPR;
    Changed = true;
  }
  return Changed;
}

namespace {
class AMDGPUDSReadAGPRLegacy : public MachineFunctionPass {
public:
  static char ID;

  AMDGPUDSReadAGPRLegacy() : MachineFunctionPass(ID) {}

  StringRef getPassName() const override { return "AMDGPU DS-read AGPR"; }

  bool runOnMachineFunction(MachineFunction &MF) override {
    return !skipFunction(MF.getFunction()) && constrainDSReads(MF);
  }

  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.setPreservesAll();
    MachineFunctionPass::getAnalysisUsage(AU);
  }
};
} // namespace

INITIALIZE_PASS(AMDGPUDSReadAGPRLegacy, DEBUG_TYPE, "AMDGPU DS-read AGPR",
                false, false)

char AMDGPUDSReadAGPRLegacy::ID = 0;
char &llvm::AMDGPUDSReadAGPRLegacyID = AMDGPUDSReadAGPRLegacy::ID;

PreservedAnalyses
AMDGPUDSReadAGPRPass::run(MachineFunction &MF,
                          MachineFunctionAnalysisManager &MFAM) {
  constrainDSReads(MF);
  return PreservedAnalyses::all();
}
