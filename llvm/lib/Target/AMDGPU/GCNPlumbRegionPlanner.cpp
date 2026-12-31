//===- GCNPlumbRegionPlanner.cpp - Cross-region plan for Plumb ------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "GCNPlumbRegionPlanner.h"
#include "GCNSubtarget.h"
#include "SIInstrInfo.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/CodeGen/LiveIntervals.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineLoopInfo.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/CodeGen/TargetSchedule.h"
#include "llvm/Support/AMDGPUAsyncStages.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/MathExtras.h"
#include <queue>

using namespace llvm;
using namespace llvm::PlumbModel;

#define DEBUG_TYPE "plumb-region-planner"

bool PlumbModel::isDSRead(const MachineInstr &MI) {
  return SIInstrInfo::isDS(MI) && MI.mayLoad() && !MI.mayStore();
}

unsigned PlumbModel::getLDSReadServiceClocks(const MachineInstr &MI,
                                             const SIInstrInfo &TII) {
  StringRef Opcode = TII.getName(MI.getOpcode());
  if (Opcode.contains("B128") || Opcode.contains("READ2_B64") ||
      Opcode.contains("READ2ST64_B64"))
    return 16;
  if (Opcode.contains("B96"))
    return 12;
  if (Opcode.contains("B64") || Opcode.contains("READ2_B32") ||
      Opcode.contains("READ2ST64_B32"))
    return 8;
  if (Opcode.contains("B16") || Opcode.contains("I16") ||
      Opcode.contains("U16"))
    return 2;
  if (Opcode.contains("B8") || Opcode.contains("I8") || Opcode.contains("U8"))
    return 1;
  return 4;
}

unsigned PlumbModel::getTRANSIssueCycles(const MachineInstr &MI) {
  assert(SIInstrInfo::isTRANS(MI));
  return AMDGPU::isDPMACCInstruction(MI.getOpcode()) ? 4 : 2;
}

unsigned PlumbModel::getVALUIssueClocks(const MachineInstr &MI,
                                        const SIInstrInfo &TII) {
  if (SIInstrInfo::isTRANS(MI))
    return getTRANSIssueCycles(MI) * ClocksPerSchedCycle;
  StringRef Opcode = TII.getName(MI.getOpcode());
  if (Opcode.contains("PERMLANE") ||
      Opcode.starts_with("V_MUL_LO_U32") || Opcode.starts_with("V_MAD_U64"))
    return 8;
  return ClocksPerSchedCycle;
}

unsigned PlumbModel::getLoadedLDSReadLatency(const MachineInstr &MI,
                                             const SIInstrInfo &TII) {
  return divideCeil(LDSFIFOSize * getLDSReadServiceClocks(MI, TII) +
                        LDSReturnLatency,
                    ClocksPerSchedCycle);
}

bool PlumbModel::isCopyStage(const MachineInstr &MI, unsigned Opcode) {
  assert(Opcode == AMDGPU::ASYNCMARK || Opcode == AMDGPU::WAIT_ASYNCMARK);
  if (MI.getOpcode() != Opcode)
    return false;
  unsigned Idx = Opcode == AMDGPU::WAIT_ASYNCMARK ? 1 : 0;
  auto Mask = AMDGPU::asyncStagesFromMaskOperand(MI.getOperand(Idx).getImm());
  return (Mask & AMDGPU::AsyncStages::BUFFER_GLOBAL_LOAD) !=
         AMDGPU::AsyncStages::NONE;
}

bool PlumbModel::isAsyncCopy(const MachineInstr &MI, const SIInstrInfo &TII) {
  return SIInstrInfo::mayWriteLDSThroughDMA(MI) &&
         TII.getAsyncStage(MI) == AMDGPU::AsyncStages::BUFFER_GLOBAL_LOAD;
}

namespace {

static bool feedsMFMA(const MachineInstr &MI, const MachineRegisterInfo &MRI) {
  for (const MachineOperand &Def : MI.all_defs())
    if (Def.getReg().isVirtual() &&
        any_of(
            MRI.use_nodbg_instructions(Def.getReg()),
            [](const MachineInstr &Use) { return SIInstrInfo::isMFMA(Use); }))
      return true;
  return false;
}

/// Estimate issue and MFMA demand in scheduler cycles.
class LengthBound {
  const SIInstrInfo &TII;
  unsigned Issue = 0;
  unsigned MFMA = 0;

public:
  explicit LengthBound(const SIInstrInfo &TII) : TII(TII) {}

  void add(const MachineInstr &MI) {
    if (MI.isMetaInstruction() || MI.isCopy())
      return;
    if (SIInstrInfo::isMFMA(MI)) {
      Issue += 2;
      MFMA += TII.getSchedModel().computeInstrLatency(&MI);
    } else if (SIInstrInfo::isVALU(MI, /*AllowLDSDMA=*/false)) {
      Issue += getVALUIssueClocks(MI, TII) / ClocksPerSchedCycle;
    } else {
      Issue += MI.getOpcode() == AMDGPU::S_ADD_U64_PSEUDO ? 2 : 1;
    }
  }

  unsigned getIssueCycles() const { return Issue; }
  unsigned getCycles() const { return std::max(Issue, MFMA); }
};

/// The loads of one region that are pending at its end.
struct PendingLoads {
  static constexpr unsigned Never = std::numeric_limits<unsigned>::max();

  struct Copy {
    const MachineInstr *MI;
    /// ASYNCMARKs from the copy to the region end.
    unsigned Marks;
    unsigned Deadline = Never;
  };
  struct Read {
    const MachineInstr *MI;
    unsigned Deadline = Never;
  };

  SmallVector<Copy, 32> Copies;
  SmallVector<Read, 32> Reads;
  /// Registers defined by the reads, with the index of the read.
  DenseMap<Register, SmallVector<unsigned, 2>> ReadRegs;
};

/// Find the earliest use along steady-state CFG paths.
class DeadlineWalk {
  // Bound the search for distant waits.
  static constexpr unsigned Horizon = 4096;

  const SIInstrInfo &TII;
  const MachineLoopInfo *MLI;
  const unsigned MaxMarks;
  PendingLoads &Pending;

  struct State {
    unsigned Cycle;
    unsigned MBB;
    unsigned Marks;
    bool operator>(const State &O) const {
      return std::tie(Cycle, MBB, Marks) > std::tie(O.Cycle, O.MBB, O.Marks);
    }
  };
  std::priority_queue<State, std::vector<State>, std::greater<State>> Queue;
  DenseMap<std::pair<unsigned, unsigned>, unsigned> Best;

  void visit(MachineBasicBlock::const_iterator I,
             MachineBasicBlock::const_iterator E, State &S) {
    LengthBound Length(TII);
    for (const MachineInstr &MI : make_range(I, E)) {
      const unsigned Cycle = S.Cycle + Length.getIssueCycles();
      if (isCopyStage(MI, AMDGPU::ASYNCMARK)) {
        S.Marks = std::min(S.Marks + 1, MaxMarks);
      } else if (isCopyStage(MI, AMDGPU::WAIT_ASYNCMARK)) {
        // WAIT_ASYNCMARK N covers all but the N latest marks.
        const unsigned N = MI.getOperand(0).getImm();
        for (PendingLoads::Copy &C : Pending.Copies)
          if (C.Marks + S.Marks > N)
            C.Deadline = std::min(C.Deadline, Cycle);
      } else if (MI.getOpcode() == AMDGPU::S_BARRIER) {
        for (PendingLoads::Read &R : Pending.Reads)
          R.Deadline = std::min(R.Deadline, Cycle);
      }
      if (!Pending.ReadRegs.empty() && !MI.isDebugInstr())
        for (const MachineOperand &MO : MI.all_uses())
          if (auto It = Pending.ReadRegs.find(MO.getReg());
              It != Pending.ReadRegs.end())
            for (unsigned R : It->second)
              Pending.Reads[R].Deadline =
                  std::min(Pending.Reads[R].Deadline, Cycle);
      Length.add(MI);
    }
    S.Cycle += Length.getCycles();
  }

  void pushSuccessors(const MachineBasicBlock &MBB, const State &S) {
    if (S.Cycle > Horizon)
      return;
    // Plan for the steady state: stay in the innermost loop.
    const MachineLoop *L = MLI ? MLI->getLoopFor(&MBB) : nullptr;
    for (const MachineBasicBlock *Succ : MBB.successors()) {
      if (L && !L->contains(Succ))
        continue;
      auto [It, New] = Best.try_emplace({Succ->getNumber(), S.Marks}, S.Cycle);
      if (!New && It->second <= S.Cycle)
        continue;
      It->second = S.Cycle;
      Queue.push({S.Cycle, unsigned(Succ->getNumber()), S.Marks});
    }
  }

public:
  DeadlineWalk(const SIInstrInfo &TII, const MachineLoopInfo *MLI,
               unsigned MaxMarks, PendingLoads &Pending)
      : TII(TII), MLI(MLI), MaxMarks(MaxMarks), Pending(Pending) {}

  void run(const MachineBasicBlock &MBB,
           MachineBasicBlock::const_iterator RegionEnd) {
    State S = {0, unsigned(MBB.getNumber()), 0};
    visit(RegionEnd, MBB.end(), S);
    pushSuccessors(MBB, S);
    while (!Queue.empty()) {
      S = Queue.top();
      Queue.pop();
      if (Best.lookup({S.MBB, S.Marks}) < S.Cycle)
        continue;
      const MachineBasicBlock &Next = *MBB.getParent()->getBlockNumbered(S.MBB);
      visit(Next.begin(), Next.end(), S);
      pushSuccessors(Next, S);
    }
  }
};

// A single drain can cover both paths through a loop diamond. Only drain
// reads consumed by local MFMAs or prefetched for MFMAs at the common latch.
static bool canDrainPrefetches(const MachineLoopInfo *MLI,
                               const MachineRegisterInfo &MRI,
                               const MachineBasicBlock &MBB,
                               ArrayRef<PendingLoads::Read> Reads,
                               const SIInstrInfo &TII, unsigned Cycles) {
  const MachineLoop *Loop = MLI ? MLI->getLoopFor(&MBB) : nullptr;
  if (Reads.size() < 3 || !Loop || Loop->getHeader() != &MBB ||
      MBB.succ_size() != 2)
    return false;

  const MachineBasicBlock *Join = nullptr;
  for (const MachineBasicBlock *Arm : MBB.successors()) {
    if (Arm->succ_size() != 1 || !Loop->contains(Arm))
      return false;
    const auto *Next = *Arm->succ_begin();
    if (Join && Next != Join)
      return false;
    Join = Next;
  }
  if (!Loop->contains(Join) || Join == &MBB || !Join->isSuccessor(&MBB))
    return false;

  unsigned Prefetches = 0, Return = 0;
  bool Local = false;
  for (const auto &R : Reads) {
    bool UsedHere = false, UsedAtJoin = false;
    for (const MachineOperand &Def : R.MI->all_defs()) {
      Register Reg = Def.getReg();
      if (!Reg.isVirtual())
        return false;
      for (const MachineInstr &Use : MRI.use_nodbg_instructions(Reg)) {
        if (!SIInstrInfo::isMFMA(Use))
          return false;
        if (Use.getParent() == &MBB)
          UsedHere = true;
        else if (Use.getParent() == Join)
          UsedAtJoin = true;
        else
          return false;
      }
    }
    if (UsedHere == UsedAtJoin)
      return false;
    Local |= UsedHere;
    if (UsedAtJoin) {
      ++Prefetches;
      Return = std::max(Return, getLoadedLDSReadLatency(*R.MI, TII));
    }
  }
  // Leave room for the minimum two-cycle prefetch spacing and return.
  return Local && Prefetches >= 2 && Cycles >= Return + 2 * (Prefetches - 1);
}

} // namespace

void GCNPlumbRegionPlanner::plan(const MachineFunction &MF,
                                 const MachineLoopInfo *MLI,
                                 ArrayRef<Region> Regions, bool ModelReadExits,
                                 LiveIntervals &LIS) {
  const SIInstrInfo &TII = *MF.getSubtarget<GCNSubtarget>().getInstrInfo();
  const MachineRegisterInfo &MRI = MF.getRegInfo();
  Drains.clear();
  DirectLoads.clear();
  CopyDeadline.clear();
  ReadExitLatency.clear();
  ReadSpacing.clear();

  const auto IV =
      AMDGPU::getIsaVersion(MF.getSubtarget<GCNSubtarget>().getCPU());
  unsigned MaxMarks = 1;
  for (const MachineBasicBlock &MBB : MF)
    for (const MachineInstr &MI : MBB)
      if (isCopyStage(MI, AMDGPU::WAIT_ASYNCMARK))
        MaxMarks = std::max<unsigned>(MaxMarks, MI.getOperand(0).getImm() + 1);

  for (auto [Begin, End] : Regions) {
    if (Begin == End)
      continue;

    MachineBasicBlock &MBB = *Begin->getParent();
    PendingLoads Pending;
    LengthBound Length(TII);
    SmallPtrSet<const MachineInstr *, 32> InRegion;
    bool CanInsertDrain = ModelReadExits;
    bool HasMFMA = false, HasDMA = false, HasMFMARead = false;
    const MachineInstr *DirectLoad = nullptr;
    unsigned DrainedReads = 0;
    for (const MachineInstr &MI : make_range(Begin, End)) {
      InRegion.insert(&MI);
      Length.add(MI);
      HasMFMA |= SIInstrInfo::isMFMA(MI);
      // Preserve existing waits and avoid draining unrelated LGKM operations.
      if (MI.getOpcode() == AMDGPU::S_WAITCNT ||
          MI.getOpcode() == AMDGPU::S_WAITCNT_soft || SIInstrInfo::isSMRD(MI) ||
          (SIInstrInfo::isDS(MI) && !isDSRead(MI)))
        CanInsertDrain = false;

      // A wait or barrier in the region already orders the earlier loads.
      if (isCopyStage(MI, AMDGPU::WAIT_ASYNCMARK)) {
        const unsigned N = MI.getOperand(0).getImm();
        llvm::erase_if(Pending.Copies, [=](const PendingLoads::Copy &C) {
          return C.Marks > N;
        });
      } else if (isCopyStage(MI, AMDGPU::ASYNCMARK)) {
        for (PendingLoads::Copy &C : Pending.Copies)
          ++C.Marks;
      } else if (MI.getOpcode() == AMDGPU::S_BARRIER) {
        Pending.Reads.clear();
        DrainedReads = 0;
      } else if (MI.getOpcode() == AMDGPU::S_WAITCNT &&
                 MI.getOperand(0).isImm() &&
                 AMDGPU::decodeLgkmcnt(IV, MI.getOperand(0).getImm()) == 0) {
        DrainedReads = Pending.Reads.size();
      } else if (isAsyncCopy(MI, TII)) {
        HasDMA = true;
        Pending.Copies.push_back({&MI, 0});
      } else if (isDSRead(MI)) {
        HasMFMARead = HasMFMARead || feedsMFMA(MI, MRI);
        Pending.Reads.push_back({&MI});
      } else if (!DirectLoad && SIInstrInfo::isMUBUF(MI) && MI.mayLoad() &&
                 !MI.mayStore() && !SIInstrInfo::isAtomic(MI) &&
                 feedsMFMA(MI, MRI)) {
        DirectLoad = &MI;
      }
    }
    if (DirectLoad && HasMFMARead && HasDMA) {
      DirectLoads.insert(DirectLoad);
      LLVM_DEBUG(dbgs() << "PLUMBPLAN mixed inputs "
                        << printMBBReference(*Begin->getParent()) << '\n');
    }
    if (Pending.Copies.empty() && Pending.Reads.empty())
      continue;

    // Insert before building the DAG so the scheduler sees read-to-wait
    // latencies. Require spare issue capacity under the MFMA length bound.
    if (CanInsertDrain && HasDMA && HasMFMA && !DirectLoad &&
        Length.getCycles() > Length.getIssueCycles() && End != MBB.end() &&
        End->isConditionalBranch() &&
        canDrainPrefetches(MLI, MRI, MBB, Pending.Reads, TII,
                           Length.getCycles())) {
      auto Pos = End;
      // Keep a physical condition register copy next to its branch.
      if (std::prev(Pos)->isCopy() &&
          std::prev(Pos)->getOperand(0).getReg().isPhysical())
        --Pos;
      const unsigned Imm =
          AMDGPU::encodeLgkmcnt(IV, AMDGPU::getWaitcntBitMask(IV), 0);
      MachineInstr *Wait =
          BuildMI(MBB, Pos, DebugLoc(), TII.get(AMDGPU::S_WAITCNT)).addImm(Imm);
      LIS.InsertMachineInstrInMaps(*Wait);
      Drains.try_emplace(&*End, Drain{Wait});
      DrainedReads = Pending.Reads.size();
      Length.add(*Wait);
      LLVM_DEBUG(dbgs() << "PLUMBPLAN inserted LGKM drain "
                        << printMBBReference(MBB) << '\n');
    }

    SmallVector<const MachineInstr *, 32> Prefetches;
    unsigned Service = 0;
    for (auto [I, R] : enumerate(Pending.Reads)) {
      if (I >= DrainedReads)
        break;
      bool UsedInRegion = false, LiveOut = false;
      for (const MachineOperand &MO : R.MI->all_defs()) {
        if (!MO.getReg().isVirtual())
          continue;
        LiveOut |= !MRI.use_nodbg_empty(MO.getReg());
        UsedInRegion |= any_of(
            MRI.use_nodbg_instructions(MO.getReg()),
            [&](const MachineInstr &User) { return InRegion.contains(&User); });
      }
      Service += getLDSReadServiceClocks(*R.MI, TII);
      if (LiveOut && !UsedInRegion)
        Prefetches.push_back(R.MI);
    }
    if (ModelReadExits) {
      Pending.Reads.erase(Pending.Reads.begin(),
                          Pending.Reads.begin() + DrainedReads);
      for (auto [I, R] : enumerate(Pending.Reads))
        for (const MachineOperand &MO : R.MI->all_defs())
          if (MO.getReg().isVirtual())
            Pending.ReadRegs[MO.getReg()].push_back(I);
    } else {
      Pending.Reads.clear();
    }

    if (!Pending.Copies.empty() || !Pending.Reads.empty())
      DeadlineWalk(TII, MLI, MaxMarks, Pending).run(MBB, End);

    LLVM_DEBUG(dbgs() << "PLUMBPLAN " << MF.getName() << ' '
                      << printMBBReference(MBB) << " length "
                      << Length.getCycles() << '\n');
    for (const PendingLoads::Copy &C : Pending.Copies) {
      if (C.Deadline == PendingLoads::Never)
        continue;
      CopyDeadline[C.MI] = C.Deadline;
      LLVM_DEBUG(dbgs() << "PLUMBPLAN   copy deadline end+" << C.Deadline
                        << ": " << *C.MI);
    }
    for (const PendingLoads::Read &R : Pending.Reads) {
      const unsigned Latency = getLoadedLDSReadLatency(*R.MI, TII);
      if (R.Deadline >= Latency)
        continue;
      ReadExitLatency[R.MI] = Latency - R.Deadline;
      LLVM_DEBUG(dbgs() << "PLUMBPLAN   read exit latency "
                        << Latency - R.Deadline << ": " << *R.MI);
    }

    // Share LDS service with the MFMA operands before the drain.
    if (Prefetches.size() < 2 || !HasMFMA)
      continue;
    const unsigned Return = getLoadedLDSReadLatency(*Prefetches.back(), TII);
    if (Length.getCycles() <= Return)
      continue;
    const unsigned Spacing = std::min<unsigned>(
        divideCeil(Service, Prefetches.size() * ClocksPerSchedCycle),
        (Length.getCycles() - Return) / (Prefetches.size() - 1));
    if (Spacing < 2)
      continue;
    for (const MachineInstr *MI : Prefetches)
      ReadSpacing[MI] = Spacing;
    LLVM_DEBUG(dbgs() << "PLUMBPLAN   prefetch reads " << Prefetches.size()
                      << " spacing " << Spacing << '\n');
  }
}

void GCNPlumbRegionPlanner::rejectRegion(Region R) {
  auto [Begin, End] = R;
  if (Drains.empty() || Begin == End || End == Begin->getParent()->end())
    return;
  if (auto It = Drains.find(&*End); It != Drains.end())
    It->second.Rejected = true;
}

void GCNPlumbRegionPlanner::finalize(LiveIntervals &LIS) {
  // The scheduler may still reference the wait until it exits the region.
  for (auto &[Branch, D] : Drains) {
    if (!D.Rejected)
      continue;
    LIS.RemoveMachineInstrFromMaps(*D.Wait);
    D.Wait->eraseFromParent();
  }
  Drains.clear();
}
