//===- AMDGPUExpandScalarAdd64.cpp ----------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "AMDGPUExpandScalarAdd64.h"
#include "AMDGPU.h"
#include "GCNSubtarget.h"
#include "SIInstrInfo.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/CodeGen/LiveIntervals.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/InitializePasses.h"

using namespace llvm;

#define DEBUG_TYPE "amdgpu-expand-scalar-add64"

static MachineOperand getHalf(const MachineOperand &Op, unsigned Sub,
                              const SIRegisterInfo &TRI, bool Undef = false) {
  if (Op.isImm()) {
    unsigned Shift = Sub == AMDGPU::sub0 ? 0 : 32;
    return MachineOperand::CreateImm(int32_t(uint64_t(Op.getImm()) >> Shift));
  }

  Register Reg = Op.getReg();
  if (Reg.isVirtual())
    Sub = TRI.composeSubRegIndices(Op.getSubReg(), Sub);
  else {
    Reg = TRI.getSubReg(Reg, Sub);
    Sub = 0;
  }
  return MachineOperand::CreateReg(Reg, Op.isDef(), /*isImp=*/false,
                                   /*isKill=*/false, Op.isDead(), Undef,
                                   /*isEarlyClobber=*/false, Sub);
}

static bool expandScalarAdds(MachineFunction &MF, SlotIndexes *Indexes,
                             LiveIntervals *LIS) {
  const auto &ST = MF.getSubtarget<GCNSubtarget>();
  if (!ST.hasGFX950Insts())
    return false;

  const SIInstrInfo &TII = *ST.getInstrInfo();
  const SIRegisterInfo &TRI = *ST.getRegisterInfo();
  bool Changed = false;
  for (MachineBasicBlock &MBB : MF) {
    for (MachineInstr &MI : make_early_inc_range(MBB)) {
      if (MI.getOpcode() != AMDGPU::S_ADD_U64_PSEUDO)
        continue;

      const MachineOperand &Dst = MI.getOperand(0);
      const MachineOperand &A = MI.getOperand(1);
      const MachineOperand &B = MI.getOperand(2);
      auto ReadsDst = [&](const MachineOperand &Src) {
        return Src.isReg() && !Src.isUndef() && Src.getReg() == Dst.getReg();
      };
      // The high add can still read a lane of the old destination.
      bool UndefLo = Dst.getReg().isVirtual() &&
                     (!Dst.getSubReg() || Dst.isUndef()) && !ReadsDst(A) &&
                     !ReadsDst(B);
      auto GetSources = [&](unsigned Sub) {
        MachineOperand LHS = getHalf(A, Sub, TRI, A.isReg() && A.isUndef());
        MachineOperand RHS = getHalf(B, Sub, TRI, B.isReg() && B.isUndef());
        if (LHS.isImm() && RHS.isImm() && LHS.getImm() != RHS.getImm() &&
            !TII.isInlineConstant(LHS, AMDGPU::OPERAND_REG_IMM_INT32) &&
            !TII.isInlineConstant(RHS, AMDGPU::OPERAND_REG_IMM_INT32)) {
          Register Lit =
              MF.getRegInfo().createVirtualRegister(&AMDGPU::SReg_32RegClass);
          BuildMI(MBB, MI, MI.getDebugLoc(), TII.get(AMDGPU::S_MOV_B32), Lit)
              .add(RHS);
          RHS = MachineOperand::CreateReg(Lit, false);
        }
        return std::pair(LHS, RHS);
      };
      auto [ALo, BLo] = GetSources(AMDGPU::sub0);
      auto [AHi, BHi] = GetSources(AMDGPU::sub1);
      BuildMI(MBB, MI, MI.getDebugLoc(), TII.get(AMDGPU::S_ADD_U32))
          .add(getHalf(Dst, AMDGPU::sub0, TRI, UndefLo))
          .add(ALo)
          .add(BLo);
      auto Hi = BuildMI(MBB, MI, MI.getDebugLoc(), TII.get(AMDGPU::S_ADDC_U32))
                    .add(getHalf(Dst, AMDGPU::sub1, TRI))
                    .add(AHi)
                    .add(BHi);
      if (MI.getOperand(3).isDead())
        Hi.setOperandDead(3);
      MI.eraseFromParent();
      Changed = true;
    }
  }
  if (!Changed)
    return false;

  MF.getProperties().resetIsSSA();
  if (LIS)
    Indexes = LIS->getSlotIndexes();
  if (Indexes)
    Indexes->reanalyze(MF);
  if (LIS)
    LIS->reanalyze(MF);
  return true;
}

namespace {
class AMDGPUExpandScalarAdd64Legacy : public MachineFunctionPass {
public:
  static char ID;
  AMDGPUExpandScalarAdd64Legacy() : MachineFunctionPass(ID) {}

  bool runOnMachineFunction(MachineFunction &MF) override {
    auto *Indexes = getAnalysisIfAvailable<SlotIndexesWrapperPass>();
    auto *LIS = getAnalysisIfAvailable<LiveIntervalsWrapperPass>();
    return expandScalarAdds(MF, Indexes ? &Indexes->getSI() : nullptr,
                            LIS ? &LIS->getLIS() : nullptr);
  }

  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.setPreservesCFG();
    AU.addUsedIfAvailable<SlotIndexesWrapperPass>();
    AU.addUsedIfAvailable<LiveIntervalsWrapperPass>();
    AU.addPreserved<SlotIndexesWrapperPass>();
    AU.addPreserved<LiveIntervalsWrapperPass>();
    MachineFunctionPass::getAnalysisUsage(AU);
  }
};
} // namespace

char AMDGPUExpandScalarAdd64Legacy::ID = 0;
char &llvm::AMDGPUExpandScalarAdd64LegacyID = AMDGPUExpandScalarAdd64Legacy::ID;

INITIALIZE_PASS_BEGIN(AMDGPUExpandScalarAdd64Legacy, DEBUG_TYPE,
                      "AMDGPU Expand Scalar Add64", false, false)
INITIALIZE_PASS_DEPENDENCY(SlotIndexesWrapperPass)
INITIALIZE_PASS_DEPENDENCY(LiveIntervalsWrapperPass)
INITIALIZE_PASS_END(AMDGPUExpandScalarAdd64Legacy, DEBUG_TYPE,
                    "AMDGPU Expand Scalar Add64", false, false)

PreservedAnalyses
AMDGPUExpandScalarAdd64Pass::run(MachineFunction &MF,
                                MachineFunctionAnalysisManager &MFAM) {
  auto *Indexes = MFAM.getCachedResult<SlotIndexesAnalysis>(MF);
  auto *LIS = MFAM.getCachedResult<LiveIntervalsAnalysis>(MF);
  if (!expandScalarAdds(MF, Indexes, LIS))
    return PreservedAnalyses::all();
  auto PA = getMachineFunctionPassPreservedAnalyses();
  PA.preserveSet<CFGAnalyses>();
  PA.preserve<SlotIndexesAnalysis>();
  PA.preserve<LiveIntervalsAnalysis>();
  return PA;
}
