//===- SIVGPRLiveThroughToAGPR.cpp ----------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Park VGPR values that live through a loop without being accessed in it in
// AGPRs, so that the machine scheduler does not see them as VGPR pressure:
//
//   preheader:                       preheader:
//                                      %a:agpr_32 = COPY %v:vgpr_32
//   loop:                     =>     loop:
//     ...                              ...
//   exit:                            exit:
//                                      %v:vgpr_32 = COPY %a:agpr_32
//     use %v                           use %v
//
// Restoring into the original register keeps every other use of it valid,
// including those on paths that bypass the loop. Parts of the register that
// become disconnected are renamed afterwards.
//
// Both copies only transfer the lanes that are active in EXEC, so each
// definition of the value must provably execute with a subset of the lanes
// active at the two copies.
//
//===----------------------------------------------------------------------===//

#include "SIVGPRLiveThroughToAGPR.h"
#include "AMDGPU.h"
#include "AMDGPULaneMaskUtils.h"
#include "GCNRegPressure.h"
#include "GCNSubtarget.h"
#include "SIMachineFunctionInfo.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/CodeGen/LiveIntervals.h"
#include "llvm/CodeGen/MFPropsModifier.h"
#include "llvm/CodeGen/MachineDominators.h"
#include "llvm/CodeGen/MachineLoopInfo.h"
#include "llvm/InitializePasses.h"

using namespace llvm;

#define DEBUG_TYPE "si-vgpr-live-through-to-agpr"

STATISTIC(NumCopied, "Number of 32-bit VGPR values kept in AGPRs over a loop");

namespace {

class SIVGPRLiveThroughToAGPR {
  MachineFunction &MF;
  const GCNSubtarget &ST;
  const SIInstrInfo &TII;
  const SIRegisterInfo &TRI;
  const AMDGPU::LaneMaskConstants &LMC;
  MachineRegisterInfo &MRI;
  LiveIntervals &LIS;
  const MachineDominatorTree &MDT;
  const MachineLoopInfo &MLI;
  unsigned NumAGPRs = 0;

  bool isExecSave(const MachineInstr &MI) const;
  bool execCoversDef(const MachineInstr &Def, const MachineBasicBlock &MBB,
                     MachineBasicBlock::const_iterator Pos) const;
  bool processLoop(const MachineLoop &L);

public:
  SIVGPRLiveThroughToAGPR(MachineFunction &MF, LiveIntervals &LIS,
                          const MachineDominatorTree &MDT,
                          const MachineLoopInfo &MLI)
      : MF(MF), ST(MF.getSubtarget<GCNSubtarget>()), TII(*ST.getInstrInfo()),
        TRI(TII.getRegisterInfo()), LMC(AMDGPU::LaneMaskConstants::get(ST)),
        MRI(MF.getRegInfo()), LIS(LIS), MDT(MDT), MLI(MLI) {}
  bool run();
};

class SIVGPRLiveThroughToAGPRLegacy : public MachineFunctionPass {
public:
  static char ID;

  SIVGPRLiveThroughToAGPRLegacy() : MachineFunctionPass(ID) {}

  bool runOnMachineFunction(MachineFunction &MF) override {
    if (skipFunction(MF.getFunction()))
      return false;
    return SIVGPRLiveThroughToAGPR(
               MF, getAnalysis<LiveIntervalsWrapperPass>().getLIS(),
               getAnalysis<MachineDominatorTreeWrapperPass>().getDomTree(),
               getAnalysis<MachineLoopInfoWrapperPass>().getLI())
        .run();
  }

  StringRef getPassName() const override {
    return "SI VGPR Live-Through To AGPR";
  }

  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.setPreservesCFG();
    AU.addRequired<LiveIntervalsWrapperPass>();
    AU.addPreserved<LiveIntervalsWrapperPass>();
    AU.addPreserved<SlotIndexesWrapperPass>();
    AU.addRequired<MachineDominatorTreeWrapperPass>();
    AU.addRequired<MachineLoopInfoWrapperPass>();
    MachineFunctionPass::getAnalysisUsage(AU);
  }

  MachineFunctionProperties getRequiredProperties() const override {
    return MachineFunctionProperties().setNoPHIs().setTracksLiveness();
  }

  MachineFunctionProperties getClearedProperties() const override {
    return MachineFunctionProperties().setIsSSA();
  }
};

} // end anonymous namespace

/// Whole wave and whole quad mode activate additional lanes, but the EXEC
/// changes are not visible before SIWholeQuadMode.
static bool mayUseInactiveLanes(const MachineFunction &MF) {
  const auto *MFI = MF.getInfo<SIMachineFunctionInfo>();
  if (MF.getFunction().getCallingConv() == CallingConv::AMDGPU_PS ||
      MFI->isWholeWaveFunction() || MFI->hasInitWholeWave())
    return true;
  for (const MachineBasicBlock &MBB : MF) {
    for (const MachineInstr &MI : MBB) {
      switch (MI.getOpcode()) {
      case AMDGPU::WQM:
      case AMDGPU::SOFT_WQM:
      case AMDGPU::STRICT_WQM:
      case AMDGPU::STRICT_WWM:
      case AMDGPU::V_SET_INACTIVE_B32:
        return true;
      default:
        break;
      }
    }
  }
  return false;
}

bool SIVGPRLiveThroughToAGPR::isExecSave(const MachineInstr &MI) const {
  return (MI.isCopy() || MI.getOpcode() == LMC.MovOpc) &&
         MI.getOperand(0).getReg().isVirtual() && MI.getOperand(1).isReg() &&
         MI.getOperand(1).getReg() == LMC.ExecReg;
}

/// \returns true if on every path from \p Def to \p Pos in \p MBB, all lanes
/// active at \p Def are active at \p Pos as well.
bool SIVGPRLiveThroughToAGPR::execCoversDef(
    const MachineInstr &Def, const MachineBasicBlock &MBB,
    MachineBasicBlock::const_iterator Pos) const {
  SmallVector<
      std::pair<const MachineBasicBlock *, MachineBasicBlock::const_iterator>>
      Worklist = {{&MBB, Pos}};
  SmallPtrSet<const MachineBasicBlock *, 16> VisitedBlocks;
  SmallPtrSet<const MachineInstr *, 8> VisitedSaves;

  // Walk backwards from Pos. Reaching Def or the function entry ends a path,
  // any EXEC write that may drop a lane of Def fails the query.
  while (!Worklist.empty()) {
    auto [BB, I] = Worklist.pop_back_val();
    bool ReachedStart = true;
    while (I != BB->begin()) {
      const MachineInstr &MI = *--I;
      if (&MI == &Def) {
        ReachedStart = false;
        break;
      }
      if (!MI.modifiesRegister(LMC.ExecReg, &TRI) || isExecSave(MI))
        continue;

      unsigned Opc = MI.getOpcode();
      bool IsOr = Opc == LMC.OrOpc || Opc == LMC.OrTermOpc;
      bool IsMov = Opc == LMC.MovOpc || Opc == LMC.MovTermOpc || MI.isCopy();
      if ((!IsOr && !IsMov) || MI.getOperand(0).getReg() != LMC.ExecReg)
        return false;

      // If an EXEC value saved after Def is restored, continue at the save.
      // Def dominating the save ensures that it is not older than Def.
      const MachineInstr *Save = nullptr;
      bool KeepsExec = false;
      for (const MachineOperand &MO : drop_begin(MI.explicit_operands())) {
        if (!MO.isReg())
          continue;
        KeepsExec |= IsOr && MO.getReg() == LMC.ExecReg;
        if (!MO.getReg().isVirtual() || MO.getSubReg() || MO.isUndef())
          continue;
        const MachineInstr *Src = MRI.getUniqueVRegDef(MO.getReg());
        if (Src && isExecSave(*Src) && MDT.dominates(&Def, Src))
          Save = Src;
      }
      if (Save) {
        if (VisitedSaves.insert(Save).second)
          Worklist.emplace_back(Save->getParent(), Save->getIterator());
        ReachedStart = false;
        break;
      }
      if (!KeepsExec)
        return false;
    }

    if (!ReachedStart)
      continue;
    for (const MachineBasicBlock *Pred : BB->predecessors())
      if (VisitedBlocks.insert(Pred).second)
        Worklist.emplace_back(Pred, Pred->end());
  }
  return true;
}

bool SIVGPRLiveThroughToAGPR::processLoop(const MachineLoop &L) {
  MachineBasicBlock *Preheader = L.getLoopPreheader();
  MachineBasicBlock *Exit = L.getUniqueExitBlock();
  if (!Preheader || !Exit || Exit->isEHPad() ||
      !all_of(Exit->predecessors(),
              [&](const MachineBasicBlock *Pred) { return L.contains(Pred); }))
    return false;

  MachineBasicBlock::iterator SavePt = Preheader->getFirstTerminator();
  MachineBasicBlock::iterator RestorePt =
      Exit->SkipPHIsLabelsAndDebug(Exit->begin());

  // Collect the registers accessed between the copies. Calls may clobber AGPRs.
  DenseSet<Register> Accessed;
  auto CollectAccessed = [&](MachineBasicBlock::iterator Begin,
                             MachineBasicBlock::iterator End) {
    for (const MachineInstr &MI :
         make_range(Begin.getInstrIterator(), End.getInstrIterator())) {
      if (MI.isDebugInstr())
        continue;
      if (MI.isCall())
        return false;
      for (const MachineOperand &MO : MI.operands()) {
        if (MO.isRegMask())
          return false;
        if (MO.isReg() && MO.getReg().isVirtual())
          Accessed.insert(MO.getReg());
      }
    }
    return true;
  };
  if (!CollectAccessed(SavePt, Preheader->end()) ||
      !CollectAccessed(Exit->begin(), RestorePt) ||
      !all_of(L.blocks(), [&](MachineBasicBlock *MBB) {
        return CollectAccessed(MBB->begin(), MBB->end());
      }))
    return false;

  const auto *MFI = MF.getInfo<SIMachineFunctionInfo>();
  SlotIndex LoopStart = LIS.getMBBStartIdx(L.getHeader());
  SmallVector<std::pair<Register, LaneBitmask>> Candidates;
  for (unsigned I = 0, E = MRI.getNumVirtRegs(); I != E; ++I) {
    Register Reg = Register::index2VirtReg(I);
    if (MRI.reg_nodbg_empty(Reg) || Accessed.contains(Reg) ||
        !LIS.hasInterval(Reg))
      continue;
    const TargetRegisterClass *RC = MRI.getRegClass(Reg);
    if (!TRI.isVGPRClass(RC) || TRI.getRegSizeInBits(*RC) % 32 != 0 ||
        MFI->checkFlag(Reg, AMDGPU::VirtRegFlag::WWM_REG))
      continue;
    LaneBitmask Live = getLiveLaneMask(Reg, LoopStart, LIS, MRI);
    if (Live.none())
      continue;

    auto IsPreserved = [&](const MachineOperand &DefMO) {
      unsigned SubReg = DefMO.getSubReg();
      if (SubReg && (TRI.getSubRegIndexLaneMask(SubReg) & Live).none())
        return true;
      const MachineInstr &Def = *DefMO.getParent();
      if (Def.isImplicitDef())
        return true;
      // Reject definitions that write lanes regardless of EXEC.
      if (!Def.isCopy() &&
          (!Def.readsRegister(LMC.ExecReg, &TRI) || SIInstrInfo::isMFMA(Def)))
        return false;
      return execCoversDef(Def, *Preheader, SavePt) &&
             execCoversDef(Def, *Exit, RestorePt);
    };
    if (all_of(MRI.def_operands(Reg), IsPreserved))
      Candidates.emplace_back(Reg, Live);
  }
  if (Candidates.empty())
    return false;

  // The combined pressure in the loop does not change, so only check that the
  // AGPR file does not overflow.
  unsigned MaxAGPRs = 0;
  GCNDownwardRPTracker RPT(LIS);
  auto UpdateMaxAGPRs = [&](const MachineBasicBlock &MBB) {
    if (MBB.empty())
      return;
    RPT.advance(MBB.begin(), MBB.end());
    MaxAGPRs = std::max(MaxAGPRs, RPT.moveMaxPressure().getAGPRNum());
  };
  UpdateMaxAGPRs(*Preheader);
  UpdateMaxAGPRs(*Exit);
  for (const MachineBasicBlock *MBB : L.blocks())
    UpdateMaxAGPRs(*MBB);
  unsigned Budget = NumAGPRs > MaxAGPRs ? NumAGPRs - MaxAGPRs : 0;

  bool Changed = false;
  for (auto [Reg, Live] : Candidates) {
    unsigned NumChannels = TRI.getRegSizeInBits(*MRI.getRegClass(Reg)) / 32;
    SmallVector<unsigned, 4> SubRegs;
    if (NumChannels == 1) {
      SubRegs.push_back(AMDGPU::NoSubRegister);
    } else {
      for (unsigned Channel = 0; Channel != NumChannels; ++Channel) {
        unsigned SubReg = SIRegisterInfo::getSubRegFromChannel(Channel);
        if ((TRI.getSubRegIndexLaneMask(SubReg) & Live).any())
          SubRegs.push_back(SubReg);
      }
    }
    if (SubRegs.size() > Budget)
      continue;
    Budget -= SubRegs.size();
    NumCopied += SubRegs.size();
    Changed = true;
    LLVM_DEBUG(dbgs() << "Moving " << printReg(Reg, &TRI) << ':'
                      << PrintLaneMask(Live) << " to " << SubRegs.size()
                      << " AGPRs over loop at "
                      << printMBBReference(*L.getHeader()) << '\n');

    SmallVector<Register, 4> AGPRs;
    for (unsigned SubReg : SubRegs) {
      Register AGPR = MRI.createVirtualRegister(&AMDGPU::AGPR_32RegClass);
      MachineInstr *Save =
          BuildMI(*Preheader, SavePt, DebugLoc(), TII.get(AMDGPU::COPY), AGPR)
              .addReg(Reg, {}, SubReg);
      // The first partial restore starts a new value of the register.
      MachineInstr *Restore =
          BuildMI(*Exit, RestorePt, DebugLoc(), TII.get(AMDGPU::COPY))
              .addReg(Reg,
                      RegState::Define |
                          getUndefRegState(SubReg && AGPRs.empty()),
                      SubReg)
              .addReg(AGPR);
      LIS.InsertMachineInstrInMaps(*Save);
      LIS.InsertMachineInstrInMaps(*Restore);
      AGPRs.push_back(AGPR);
    }

    LIS.removeInterval(Reg);
    SmallVector<LiveInterval *, 4> SplitLIs;
    LIS.splitSeparateComponents(LIS.createAndComputeVirtRegInterval(Reg),
                                SplitLIs);
    for (Register AGPR : AGPRs)
      LIS.createAndComputeVirtRegInterval(AGPR);
  }
  return Changed;
}

bool SIVGPRLiveThroughToAGPR::run() {
  // Older targets cannot copy between VGPRs and AGPRs freely, and the benefit
  // has only been considered for gfx950.
  if (!ST.hasGFX950Insts() || MLI.empty() || mayUseInactiveLanes(MF))
    return false;

  NumAGPRs = count_if(AMDGPU::AGPR_32RegClass, [&](MCPhysReg Reg) {
    return MRI.isAllocatable(Reg) && !MRI.isPhysRegUsed(Reg);
  });
  if (!NumAGPRs)
    return false;

  bool Changed = false;
  for (const MachineLoop *L : MLI.getLoopsInPreorder())
    Changed |= processLoop(*L);
  return Changed;
}

char SIVGPRLiveThroughToAGPRLegacy::ID = 0;

char &llvm::SIVGPRLiveThroughToAGPRLegacyID = SIVGPRLiveThroughToAGPRLegacy::ID;

INITIALIZE_PASS_BEGIN(SIVGPRLiveThroughToAGPRLegacy, DEBUG_TYPE,
                      "SI VGPR Live-Through To AGPR", false, false)
INITIALIZE_PASS_DEPENDENCY(LiveIntervalsWrapperPass)
INITIALIZE_PASS_DEPENDENCY(MachineDominatorTreeWrapperPass)
INITIALIZE_PASS_DEPENDENCY(MachineLoopInfoWrapperPass)
INITIALIZE_PASS_END(SIVGPRLiveThroughToAGPRLegacy, DEBUG_TYPE,
                    "SI VGPR Live-Through To AGPR", false, false)

PreservedAnalyses
SIVGPRLiveThroughToAGPRPass::run(MachineFunction &MF,
                                 MachineFunctionAnalysisManager &MFAM) {
  MFPropsModifier _(*this, MF);
  if (!SIVGPRLiveThroughToAGPR(MF, MFAM.getResult<LiveIntervalsAnalysis>(MF),
                               MFAM.getResult<MachineDominatorTreeAnalysis>(MF),
                               MFAM.getResult<MachineLoopAnalysis>(MF))
           .run())
    return PreservedAnalyses::all();

  auto PA = getMachineFunctionPassPreservedAnalyses();
  PA.preserve<SlotIndexesAnalysis>();
  PA.preserve<LiveIntervalsAnalysis>();
  PA.preserveSet<CFGAnalyses>();
  return PA;
}
