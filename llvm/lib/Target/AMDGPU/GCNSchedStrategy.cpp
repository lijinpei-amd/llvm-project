//===-- GCNSchedStrategy.cpp - GCN Scheduler Strategy ---------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
/// \file
/// This contains a MachineSchedStrategy implementation for maximizing wave
/// occupancy on GCN hardware.
///
/// This pass will apply multiple scheduling stages to the same function.
/// Regions are first recorded in GCNScheduleDAGMILive::schedule. The actual
/// entry point for the scheduling of those regions is
/// GCNScheduleDAGMILive::runSchedStages.

/// Generally, the reason for having multiple scheduling stages is to account
/// for the kernel-wide effect of register usage on occupancy.  Usually, only a
/// few scheduling regions will have register pressure high enough to limit
/// occupancy for the kernel, so constraints can be relaxed to improve ILP in
/// other regions.
///
//===----------------------------------------------------------------------===//

#include "GCNSchedStrategy.h"
#include "AMDGPUCacheCapacityHazardRecognizer.h"
#include "AMDGPUIGroupLP.h"
#include "GCNHazardRecognizer.h"
#include "GCNRegPressure.h"
#include "GCNRematStrategy.h"
#include "GCNRewriteMFMAForm.h"
#include "SIInstrInfo.h"
#include "SIMachineFunctionInfo.h"
#include "Utils/AMDGPUBaseInfo.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/CodeGen/CalcSpillWeights.h"
#include "llvm/CodeGen/MachineBasicBlock.h"
#include "llvm/CodeGen/MachineBlockFrequencyInfo.h"
#include "llvm/CodeGen/MachineLoopInfo.h"
#include "llvm/CodeGen/MachineMemOperand.h"
#include "llvm/CodeGen/MachineOperand.h"
#include "llvm/CodeGen/MultiHazardRecognizer.h"
#include "llvm/CodeGen/RegisterPressure.h"
#include "llvm/MC/MCSchedule.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Support/AMDGPUAsyncStages.h"
#include "llvm/Support/ErrorHandling.h"
#include <limits>
#include <vector>

#define DEBUG_TYPE "machine-scheduler"
#define DEBUG_TYPE_STALL_RETRY "plumb-sched-retry"

using namespace llvm;

bool VGPRThresholdParser::parse(cl::Option &O, StringRef ArgName, StringRef Arg,
                                unsigned &Value) {
  if (Arg.getAsInteger(0, Value))
    return O.error("'" + Arg + "' value invalid for uint argument!");

  if (Value > 100)
    return O.error("'" + Arg + "' value must be in the range [0, 100]!");

  return false;
}

cl::opt<unsigned, false, VGPRThresholdParser> llvm::VGPRThresholdPercentOpt(
    "amdgpu-vgpr-threshold-percent", cl::Hidden,
    cl::desc("Percent of VGPR limits that we should use as RP threshold "
             "during scheduling. We have two limits relevant to scheduling: "
             "Critical (avoid decreasing occupancy), Excess (avoid spilling). "
             "This flag scales both limits back by an equal percent: (0 = use "
             " default calculation, 1-100 = use percentage), default: 0"),
    cl::init(0));

const unsigned ScheduleMetrics::ScaleFactor = 100;

GCNSchedStrategy::GCNSchedStrategy(const MachineSchedContext *C)
    : GenericScheduler(C),
      CLOpts(C->MF->getSubtarget<GCNSubtarget>().getCLOpts()),
      TargetOccupancy(0), MF(nullptr), DownwardTracker(*C->LIS),
      UpwardTracker(*C->LIS), HasHighPressure(false) {
  if (CLOpts.use_amdgpu_trackers != BoolOrDefault::Default)
    GCNTrackersOverride = CLOpts.use_amdgpu_trackers == BoolOrDefault::True;
  VGPRThresholdPercent = VGPRThresholdPercentOpt;
}

void GCNSchedStrategy::initialize(ScheduleDAGMI *DAG) {
  GenericScheduler::initialize(DAG);

  MF = &DAG->MF;

  const GCNSubtarget &ST = MF->getSubtarget<GCNSubtarget>();

  SGPRExcessLimit =
      Context->RegClassInfo->getNumAllocatableRegs(&AMDGPU::SGPR_32RegClass);
  VGPRExcessLimit =
      Context->RegClassInfo->getNumAllocatableRegs(&AMDGPU::VGPR_32RegClass);
  AGPRExcessLimit =
      Context->RegClassInfo->getNumAllocatableRegs(&AMDGPU::AGPR_32RegClass);

  ArchVGPRBankLimit = VGPRExcessLimit;
  AGPRBankLimit = AGPRExcessLimit;
  UnifiedVGPRExcessLimit = ST.hasGFX90AInsts() ? ST.getMaxNumVGPRs(*MF) : 0;

  SIMachineFunctionInfo &MFI = *MF->getInfo<SIMachineFunctionInfo>();
  // Set the initial TargetOccupnacy to the maximum occupancy that we can
  // achieve for this function. This effectively sets a lower bound on the
  // 'Critical' register limits in the scheduler.
  // Allow for lower occupancy targets if kernel is wave limited or memory
  // bound, and using the relaxed occupancy feature.
  TargetOccupancy = CLOpts.schedule_relaxed_occupancy
                        ? MFI.getMinAllowedOccupancy()
                        : MFI.getOccupancy();
  SGPRCriticalLimit =
      std::min(ST.getMaxNumSGPRs(TargetOccupancy, true), SGPRExcessLimit);

  if (!KnownExcessRP) {
    // Preserve the combined occupancy budget before clamping to one bank.
    UnifiedVGPRCriticalLimit =
        ST.getMaxNumVGPRs(TargetOccupancy, MFI.getDynamicVGPRBlockSize());
    VGPRCriticalLimit = std::min(UnifiedVGPRCriticalLimit, VGPRExcessLimit);
  } else {
    // This is similar to ST.getMaxNumVGPRs(TargetOccupancy) result except
    // returns a reasonably small number for targets with lots of VGPRs, such
    // as GFX10 and GFX11.
    LLVM_DEBUG(dbgs() << "Region is known to spill, use alternative "
                         "VGPRCriticalLimit calculation method.\n");
    unsigned DynamicVGPRBlockSize = MFI.getDynamicVGPRBlockSize();
    unsigned Granule =
        AMDGPU::IsaInfo::getVGPRAllocGranule(ST, DynamicVGPRBlockSize);
    unsigned Addressable =
        AMDGPU::IsaInfo::getAddressableNumVGPRs(ST, DynamicVGPRBlockSize);
    unsigned VGPRBudget = alignDown(Addressable / TargetOccupancy, Granule);
    VGPRBudget = std::max(VGPRBudget, Granule);
    UnifiedVGPRCriticalLimit = VGPRBudget;
    VGPRCriticalLimit = std::min(VGPRBudget, VGPRExcessLimit);
  }

  // Reuse VGPR critical limit
  AGPRCriticalLimit = std::min(VGPRCriticalLimit, AGPRExcessLimit);

  // Apply VGPR excess threshold percentage if specified.
  if (VGPRThresholdPercent > 0) {
    [[maybe_unused]] unsigned OriginalVGPRExcessLimit = VGPRExcessLimit;
    [[maybe_unused]] unsigned OriginalVGPRCriticalLimit = VGPRCriticalLimit;
    VGPRExcessLimit = (VGPRThresholdPercent * VGPRExcessLimit + 99) / 100;
    VGPRCriticalLimit = (VGPRThresholdPercent * VGPRCriticalLimit + 99) / 100;
    UnifiedVGPRCriticalLimit =
        (VGPRThresholdPercent * UnifiedVGPRCriticalLimit + 99) / 100;
    LLVM_DEBUG(dbgs() << "Applied VGPR excess threshold "
                      << VGPRThresholdPercent << "%, VGPRExcessLimit: "
                      << OriginalVGPRExcessLimit << " -> " << VGPRExcessLimit
                      << ". VGPRCriticalLimit: " << OriginalVGPRCriticalLimit
                      << " -> " << VGPRCriticalLimit << '\n');
  } else {
    VGPRExcessLimit -= std::min(VGPRLimitBias + ErrorMargin, VGPRExcessLimit);
    VGPRCriticalLimit -=
        std::min(VGPRLimitBias + ErrorMargin, VGPRCriticalLimit);
    UnifiedVGPRCriticalLimit -=
        std::min(VGPRLimitBias + ErrorMargin, UnifiedVGPRCriticalLimit);
  }

  // Subtract error margin and bias from register limits and avoid overflow.
  SGPRCriticalLimit -= std::min(SGPRLimitBias + ErrorMargin, SGPRCriticalLimit);
  SGPRExcessLimit -= std::min(SGPRLimitBias + ErrorMargin, SGPRExcessLimit);

  AGPRExcessLimit -= std::min(VGPRLimitBias + ErrorMargin, AGPRExcessLimit);
  AGPRCriticalLimit -= std::min(VGPRLimitBias + ErrorMargin, AGPRCriticalLimit);

  LLVM_DEBUG(dbgs() << "VGPRCriticalLimit = " << VGPRCriticalLimit
                    << ", UnifiedVGPRCriticalLimit = "
                    << UnifiedVGPRCriticalLimit
                    << ", VGPRExcessLimit = " << VGPRExcessLimit
                    << ", AGPRCriticalLimit = " << AGPRCriticalLimit
                    << ", AGPRExcessLimit = " << AGPRExcessLimit
                    << ", SGPRCriticalLimit = " << SGPRCriticalLimit
                    << ", SGPRExcessLimit = " << SGPRExcessLimit << "\n\n");
}

/// Checks whether \p SU can use the cached DAG pressure diffs to compute the
/// current register pressure.
///
/// This works for the common case, but it has a few exceptions that have been
/// observed through trial and error:
///   - Explicit physical register operands
///   - Implicit allocatable physical register operands
///   - Subregister definitions
///
/// In all of those cases, PressureDiff doesn't represent the actual pressure,
/// and querying LiveIntervals through the RegPressureTracker is needed to get
/// an accurate value.
///
/// We should eventually only use PressureDiff for maximum performance, but this
/// already allows 80% of SUs to take the fast path without changing scheduling
/// at all. Further changes would either change scheduling, or require a lot
/// more logic to recover an accurate pressure estimate from the PressureDiffs.
static bool canUsePressureDiffs(const SUnit &SU,
                                const MachineRegisterInfo &MRI) {
  if (!SU.isInstr())
    return false;

  // Cannot use pressure diffs for subregister defs or with tracked physregs,
  // it's imprecise in both cases. For a bundle, check the instructions inside
  // it: the BUNDLE header only has implicit operands.
  for (const auto &Op : const_mi_bundle_ops(*SU.getInstr())) {
    if (!Op.isReg())
      continue;
    if (Op.isImplicit()) {
      if (Op.getReg().isPhysical() && MRI.isAllocatable(Op.getReg()))
        return false;
      continue;
    }
    if (Op.getReg().isPhysical() ||
        (Op.isDef() && Op.getSubReg() != AMDGPU::NoSubRegister))
      return false;
  }
  return true;
}

std::pair<unsigned, unsigned>
GCNSchedStrategy::getBankedPressure(const GCNRegPressure &RP) const {
  if (!CLOpts.avgpr_banking)
    return {RP.getArchVGPRNum(), RP.getAGPRNum()};
  return RP.getBankedVGPRNum(ArchVGPRBankLimit, AGPRBankLimit);
}

/// Fills \p Pressure and \p MaxPressure, indexed by pressure set, with the
/// generic RegPressureTracker's pressure after scheduling \p SU.
static void getRegisterPressures(bool AtTop,
                                 const RegPressureTracker &RPTracker, SUnit *SU,
                                 std::vector<unsigned> &Pressure,
                                 std::vector<unsigned> &MaxPressure) {
  // getDownwardPressure() and getUpwardPressure() make temporary changes to
  // the tracker, so we need to pass those function a non-const copy.
  RegPressureTracker &TempTracker = const_cast<RegPressureTracker &>(RPTracker);
  AtTop ? TempTracker.getDownwardPressure(SU->getInstr(), Pressure, MaxPressure)
        : TempTracker.getUpwardPressure(SU->getInstr(), Pressure, MaxPressure);
}

GCNRegPressure
GCNSchedStrategy::getGCNTrackerPressure(bool AtTop, SUnit *SU,
                                        const SIRegisterInfo *SRI) const {
  MachineInstr *MI = SU->getInstr();
  if (AtTop)
    return DownwardTracker.bumpDownwardPressure(MI, SRI);
  GCNRegPressure NewPressure = UpwardTracker.bumpUpwardPressure(*MI);
#ifdef EXPENSIVE_CHECKS
  GCNUpwardRPTracker TempUpwardTracker(UpwardTracker);
  TempUpwardTracker.recede(*MI);
  assert(NewPressure == TempUpwardTracker.getPressure() &&
         "bumpUpwardPressure disagrees with recede");
#endif
  return NewPressure;
}

void GCNSchedStrategy::initCandidate(SchedCandidate &Cand, SUnit *SU,
                                     bool AtTop,
                                     const RegPressureTracker &RPTracker,
                                     const SIRegisterInfo *SRI,
                                     unsigned SGPRPressure,
                                     unsigned VGPRPressure,
                                     unsigned AGPRPressure, bool IsBottomUp) {
  Cand.SU = SU;
  Cand.AtTop = AtTop;

  if (!DAG->isTrackingPressure())
    return;

  unsigned NewSGPRPressure, NewVGPRPressure, NewAGPRPressure;
  // Only computed when the GCN trackers are in use.
  unsigned CandUnifiedVGPRPressure = 0;
  if (useGCNTrackers()) {
    GCNRegPressure NewPressure = getGCNTrackerPressure(AtTop, SU, SRI);
    NewSGPRPressure = NewPressure.getSGPRNum();
    std::tie(NewVGPRPressure, NewAGPRPressure) = getBankedPressure(NewPressure);
    CandUnifiedVGPRPressure = GCNRegPressure::getBankedUnifiedVGPRNum(
        NewVGPRPressure, NewAGPRPressure);
  } else {
    Pressure.clear();
    MaxPressure.clear();

    // We try to use the cached PressureDiffs in the ScheduleDAG whenever
    // possible over querying the RegPressureTracker.
    //
    // RegPressureTracker will make a lot of LIS queries which are very
    // expensive, it is considered a slow function in this context.
    //
    // PressureDiffs are precomputed and cached, and getPressureDiff is just a
    // trivial lookup into an array. It is pretty much free.
    //
    // In EXPENSIVE_CHECKS, we always query RPTracker to verify the results of
    // PressureDiffs.
    if (AtTop || !canUsePressureDiffs(*SU, DAG->MRI)) {
      getRegisterPressures(AtTop, RPTracker, SU, Pressure, MaxPressure);
    } else {
      // Reserve 4 slots.
      Pressure.resize(4, 0);
      Pressure[AMDGPU::RegisterPressureSets::SReg_32] = SGPRPressure;
      Pressure[AMDGPU::RegisterPressureSets::VGPR_32] = VGPRPressure;
      Pressure[AMDGPU::RegisterPressureSets::AGPR_32] = AGPRPressure;

      for (const auto &Diff : DAG->getPressureDiff(SU)) {
        if (!Diff.isValid())
          continue;
        // PressureDiffs is always bottom-up so if we're working top-down we
        // need to invert its sign.
        Pressure[Diff.getPSet()] +=
            (IsBottomUp ? Diff.getUnitInc() : -Diff.getUnitInc());
      }

#ifdef EXPENSIVE_CHECKS
      std::vector<unsigned> CheckPressure, CheckMaxPressure;
      getRegisterPressures(AtTop, RPTracker, SU, CheckPressure,
                           CheckMaxPressure);
      if (Pressure[AMDGPU::RegisterPressureSets::SReg_32] !=
              CheckPressure[AMDGPU::RegisterPressureSets::SReg_32] ||
          Pressure[AMDGPU::RegisterPressureSets::VGPR_32] !=
              CheckPressure[AMDGPU::RegisterPressureSets::VGPR_32] ||
          Pressure[AMDGPU::RegisterPressureSets::AGPR_32] !=
              CheckPressure[AMDGPU::RegisterPressureSets::AGPR_32]) {
        errs() << "Register Pressure is inaccurate when calculated through "
                  "PressureDiff\n"
               << "SGPR got " << Pressure[AMDGPU::RegisterPressureSets::SReg_32]
               << ", expected "
               << CheckPressure[AMDGPU::RegisterPressureSets::SReg_32] << "\n"
               << "VGPR got " << Pressure[AMDGPU::RegisterPressureSets::VGPR_32]
               << ", expected "
               << CheckPressure[AMDGPU::RegisterPressureSets::VGPR_32] << "\n"
               << "AGPR got " << Pressure[AMDGPU::RegisterPressureSets::AGPR_32]
               << ", expected "
               << CheckPressure[AMDGPU::RegisterPressureSets::AGPR_32] << "\n";
        report_fatal_error("inaccurate register pressure calculation");
      }
#endif
    }

    NewSGPRPressure = Pressure[AMDGPU::RegisterPressureSets::SReg_32];
    NewVGPRPressure = Pressure[AMDGPU::RegisterPressureSets::VGPR_32];
    NewAGPRPressure = Pressure[AMDGPU::RegisterPressureSets::AGPR_32];
  }

  // If two instructions increase the pressure of different register sets
  // by the same amount, the generic scheduler will prefer to schedule the
  // instruction that increases the set with the least amount of registers,
  // which in our case would be SGPRs.  This is rarely what we want, so
  // when we report excess/critical register pressure, we do it either
  // only for VGPRs, AGPRs or SGPRs. Priority: VGPR > AGPR > SGPR.

  // FIXME: Better heuristics to determine whether to prefer SGPRs or VGPRs.
  const unsigned MaxVGPRPressureInc = 16;
  bool ShouldTrackVGPRs = VGPRPressure + MaxVGPRPressureInc >= VGPRExcessLimit;
  bool ShouldTrackAGPRs = AGPRExcessLimit > 0 && !ShouldTrackVGPRs &&
                          AGPRPressure + MaxVGPRPressureInc >= AGPRExcessLimit;
  bool ShouldTrackSGPRs =
      !ShouldTrackVGPRs && !ShouldTrackAGPRs && SGPRPressure >= SGPRExcessLimit;
  // FIXME: We have to enter REG-EXCESS before we reach the actual threshold
  // to increase the likelihood we don't go over the limits.  We should improve
  // the analysis to look through dependencies to find the path with the least
  // register pressure.
  // We only need to update the RPDelta for instructions that increase register
  // pressure. Instructions that decrease or keep reg pressure the same will be
  // marked as RegExcess in tryCandidate() when they are compared with
  // instructions that increase the register pressure.
  if (ShouldTrackVGPRs && NewVGPRPressure >= VGPRExcessLimit) {
    HasHighPressure = true;
    Cand.RPDelta.Excess = PressureChange(AMDGPU::RegisterPressureSets::VGPR_32);
    Cand.RPDelta.Excess.setUnitInc(NewVGPRPressure - VGPRExcessLimit);
  }

  if (ShouldTrackAGPRs && NewAGPRPressure >= AGPRExcessLimit) {
    HasHighPressure = true;
    Cand.RPDelta.Excess = PressureChange(AMDGPU::RegisterPressureSets::AGPR_32);
    Cand.RPDelta.Excess.setUnitInc(NewAGPRPressure - AGPRExcessLimit);
  }

  if (ShouldTrackSGPRs && NewSGPRPressure >= SGPRExcessLimit) {
    HasHighPressure = true;
    Cand.RPDelta.Excess = PressureChange(AMDGPU::RegisterPressureSets::SReg_32);
    Cand.RPDelta.Excess.setUnitInc(NewSGPRPressure - SGPRExcessLimit);
  }

  // Because of alignment padding, the combined file can overflow when both
  // banks are within limits. This check catches overflow that the others above
  // miss.
  if (CLOpts.avgpr_banking && UnifiedVGPRExcessLimit &&
      CandUnifiedVGPRPressure >= UnifiedVGPRExcessLimit) {
    HasHighPressure = true;
    int UnifiedExcess = CandUnifiedVGPRPressure - UnifiedVGPRExcessLimit;
    PressureChange &Excess = Cand.RPDelta.Excess;
    bool HasBankExcess =
        Excess.isValid() &&
        Excess.getPSet() != AMDGPU::RegisterPressureSets::SReg_32;
    if (!HasBankExcess || UnifiedExcess > Excess.getUnitInc()) {
      Excess = PressureChange(AMDGPU::RegisterPressureSets::VGPR_32);
      Excess.setUnitInc(UnifiedExcess);
    }
  }

  // Register pressure is considered 'CRITICAL' if it is approaching a value
  // that would reduce the wave occupancy for the execution unit.  When
  // register pressure is 'CRITICAL', increasing SGPR, VGPR, and AGPR
  // pressure all has the same cost, so we pick the most critical type.

  // Unified targets allocate both vector banks from the same occupancy budget.
  // Keep the bank pressures above for excess checks, and do not align VGPRs
  // when there are no AGPRs, matching GCNRegPressure::getVGPRNum().
  bool UnifiedVGPRFile = MF->getSubtarget<GCNSubtarget>().hasGFX90AInsts();
  unsigned VectorCriticalLimit = VGPRCriticalLimit;
  if (UnifiedVGPRFile) {
    if (NewAGPRPressure)
      NewVGPRPressure = GCNRegPressure::getUnifiedVGPRNum(NewVGPRPressure,
                                                          NewAGPRPressure, 0);
    VectorCriticalLimit = UnifiedVGPRCriticalLimit;
  }

  int SGPRDelta = NewSGPRPressure - SGPRCriticalLimit;
  int VGPRDelta = NewVGPRPressure - VectorCriticalLimit;
  int AGPRDelta = !UnifiedVGPRFile && AGPRExcessLimit > 0
                      ? NewAGPRPressure - AGPRCriticalLimit
                      : std::numeric_limits<int>::min();

  if (SGPRDelta >= 0 || VGPRDelta >= 0 || AGPRDelta >= 0) {
    HasHighPressure = true;
    // Pick the most critical type.
    if (VGPRDelta >= SGPRDelta && VGPRDelta >= AGPRDelta) {
      Cand.RPDelta.CriticalMax =
          PressureChange(AMDGPU::RegisterPressureSets::VGPR_32);
      Cand.RPDelta.CriticalMax.setUnitInc(VGPRDelta);
    } else if (AGPRDelta >= SGPRDelta) {
      Cand.RPDelta.CriticalMax =
          PressureChange(AMDGPU::RegisterPressureSets::AGPR_32);
      Cand.RPDelta.CriticalMax.setUnitInc(AGPRDelta);
    } else {
      Cand.RPDelta.CriticalMax =
          PressureChange(AMDGPU::RegisterPressureSets::SReg_32);
      Cand.RPDelta.CriticalMax.setUnitInc(SGPRDelta);
    }
  }
}

static bool shouldCheckPending(unsigned PendingQueueLimit, SchedBoundary &Zone,
                               const TargetSchedModel *SchedModel) {
  bool HasBufferedModel =
      SchedModel->hasInstrSchedModel() && SchedModel->getMicroOpBufferSize();
  unsigned Combined = Zone.Available.size() + Zone.Pending.size();
  return Combined <= PendingQueueLimit && HasBufferedModel;
}

static SUnit *pickOnlyChoice(unsigned PendingQueueLimit, SchedBoundary &Zone,
                             const TargetSchedModel *SchedModel) {
  // pickOnlyChoice() releases pending instructions and checks for new hazards.
  SUnit *OnlyChoice = Zone.pickOnlyChoice();
  if (!shouldCheckPending(PendingQueueLimit, Zone, SchedModel) ||
      Zone.Pending.empty())
    return OnlyChoice;

  return nullptr;
}

void GCNSchedStrategy::printCandidateDecision(const SchedCandidate &Current,
                                              const SchedCandidate &Preferred) {
  LLVM_DEBUG({
    dbgs() << "Prefer:\t\t";
    DAG->dumpNode(*Preferred.SU);

    if (Current.SU) {
      dbgs() << "Not:\t";
      DAG->dumpNode(*Current.SU);
    }

    dbgs() << "Reason:\t\t";
    traceCandidate(Preferred);
  });
}

// This function is mostly cut and pasted from
// GenericScheduler::pickNodeFromQueue()
void GCNSchedStrategy::pickNodeFromQueue(SchedBoundary &Zone,
                                         const CandPolicy &ZonePolicy,
                                         const RegPressureTracker &RPTracker,
                                         SchedCandidate &Cand, bool &IsPending,
                                         bool IsBottomUp, bool ReadyNowOnly,
                                         function_ref<bool(SUnit *)> Filter) {
  const SIRegisterInfo *SRI = static_cast<const SIRegisterInfo *>(TRI);
  ArrayRef<unsigned> Pressure = RPTracker.getRegSetPressureAtPos();
  unsigned SGPRPressure = 0;
  unsigned VGPRPressure = 0;
  unsigned AGPRPressure = 0;
  IsPending = false;
  if (DAG->isTrackingPressure()) {
    if (!useGCNTrackers()) {
      SGPRPressure = Pressure[AMDGPU::RegisterPressureSets::SReg_32];
      VGPRPressure = Pressure[AMDGPU::RegisterPressureSets::VGPR_32];
      AGPRPressure = Pressure[AMDGPU::RegisterPressureSets::AGPR_32];
    } else {
      GCNRPTracker *T = IsBottomUp
                            ? static_cast<GCNRPTracker *>(&UpwardTracker)
                            : static_cast<GCNRPTracker *>(&DownwardTracker);
      SGPRPressure = T->getPressure().getSGPRNum();
      std::tie(VGPRPressure, AGPRPressure) =
          getBankedPressure(T->getPressure());
    }
  }
  LLVM_DEBUG(dbgs() << "Available Q:\n");
  ReadyQueue &AQ = Zone.Available;
  for (SUnit *SU : AQ) {
    if ((ReadyNowOnly && SU->TopReadyCycle > Zone.getCurrCycle()) ||
        (Filter && !Filter(SU)))
      continue;

    SchedCandidate TryCand(ZonePolicy);
    initCandidate(TryCand, SU, Zone.isTop(), RPTracker, SRI, SGPRPressure,
                  VGPRPressure, AGPRPressure, IsBottomUp);
    // Pass SchedBoundary only when comparing nodes from the same boundary.
    SchedBoundary *ZoneArg = Cand.AtTop == TryCand.AtTop ? &Zone : nullptr;
    tryCandidate(Cand, TryCand, ZoneArg);
    if (TryCand.Reason != NoCand) {
      // Initialize resource delta if needed in case future heuristics query it.
      if (TryCand.ResDelta == SchedResourceDelta())
        TryCand.initResourceDelta(Zone.DAG, SchedModel);
      LLVM_DEBUG(printCandidateDecision(Cand, TryCand));
      Cand.setBest(TryCand);
    } else {
      printCandidateDecision(TryCand, Cand);
    }
  }

  if (ReadyNowOnly ||
      !shouldCheckPending(CLOpts.scheduler_pending_queue_limit, Zone, SchedModel))
    return;

  LLVM_DEBUG(dbgs() << "Pending Q:\n");
  ReadyQueue &PQ = Zone.Pending;
  for (SUnit *SU : PQ) {

    SchedCandidate TryCand(ZonePolicy);
    initCandidate(TryCand, SU, Zone.isTop(), RPTracker, SRI, SGPRPressure,
                  VGPRPressure, AGPRPressure, IsBottomUp);
    // Pass SchedBoundary only when comparing nodes from the same boundary.
    SchedBoundary *ZoneArg = Cand.AtTop == TryCand.AtTop ? &Zone : nullptr;
    tryPendingCandidate(Cand, TryCand, ZoneArg);
    if (TryCand.Reason != NoCand) {
      // Initialize resource delta if needed in case future heuristics query it.
      if (TryCand.ResDelta == SchedResourceDelta())
        TryCand.initResourceDelta(Zone.DAG, SchedModel);
      LLVM_DEBUG(printCandidateDecision(Cand, TryCand));
      IsPending = true;
      Cand.setBest(TryCand);
    } else {
      printCandidateDecision(TryCand, Cand);
    }
  }
}

// This function is mostly cut and pasted from
// GenericScheduler::pickNodeBidirectional()
SUnit *GCNSchedStrategy::pickNodeBidirectional(bool &IsTopNode,
                                               bool &PickedPending) {
  // Schedule as far as possible in the direction of no choice. This is most
  // efficient, but also provides the best heuristics for CriticalPSets.
  if (SUnit *SU = pickOnlyChoice(CLOpts.scheduler_pending_queue_limit, Bot,
                                 SchedModel)) {
    IsTopNode = false;
    return SU;
  }
  if (SUnit *SU = pickOnlyChoice(CLOpts.scheduler_pending_queue_limit, Top,
                                 SchedModel)) {
    IsTopNode = true;
    return SU;
  }
  // Set the bottom-up policy based on the state of the current bottom zone
  // and the instructions outside the zone, including the top zone.
  CandPolicy BotPolicy;
  setPolicy(BotPolicy, /*IsPostRA=*/false, Bot, &Top);
  // Set the top-down policy based on the state of the current top zone and
  // the instructions outside the zone, including the bottom zone.
  CandPolicy TopPolicy;
  setPolicy(TopPolicy, /*IsPostRA=*/false, Top, &Bot);

  bool BotPending = false;
  // See if BotCand is still valid (because we previously scheduled from Top).
  LLVM_DEBUG(dbgs() << "Picking from Bot:\n");
  if (!BotCand.isValid() || BotCand.SU->isScheduled ||
      BotCand.Policy != BotPolicy) {
    BotCand.reset(CandPolicy());
    pickNodeFromQueue(Bot, BotPolicy, DAG->getBotRPTracker(), BotCand,
                      BotPending,
                      /*IsBottomUp=*/true);
    assert(BotCand.Reason != NoCand && "failed to find the first candidate");
  } else {
    LLVM_DEBUG(traceCandidate(BotCand));
#ifndef NDEBUG
    if (shouldVerifyScheduling(DAG->MF)) {
      SchedCandidate TCand;
      TCand.reset(CandPolicy());
      pickNodeFromQueue(Bot, BotPolicy, DAG->getBotRPTracker(), TCand,
                        BotPending,
                        /*IsBottomUp=*/true);
      assert(TCand.SU == BotCand.SU &&
             "Last pick result should correspond to re-picking right now");
    }
#endif
  }

  bool TopPending = false;
  // Check if the top Q has a better candidate.
  LLVM_DEBUG(dbgs() << "Picking from Top:\n");
  if (!TopCand.isValid() || TopCand.SU->isScheduled ||
      TopCand.Policy != TopPolicy) {
    TopCand.reset(CandPolicy());
    pickNodeFromQueue(Top, TopPolicy, DAG->getTopRPTracker(), TopCand,
                      TopPending,
                      /*IsBottomUp=*/false);
    assert(TopCand.Reason != NoCand && "failed to find the first candidate");
  } else {
    LLVM_DEBUG(traceCandidate(TopCand));
#ifndef NDEBUG
    if (shouldVerifyScheduling(DAG->MF)) {
      SchedCandidate TCand;
      TCand.reset(CandPolicy());
      pickNodeFromQueue(Top, TopPolicy, DAG->getTopRPTracker(), TCand,
                        TopPending,
                        /*IsBottomUp=*/false);
      assert(TCand.SU == TopCand.SU &&
             "Last pick result should correspond to re-picking right now");
    }
#endif
  }

  // Pick best from BotCand and TopCand.
  LLVM_DEBUG(dbgs() << "Top Cand: "; traceCandidate(TopCand);
             dbgs() << "Bot Cand: "; traceCandidate(BotCand););
  SchedCandidate Cand = BotPending ? TopCand : BotCand;
  SchedCandidate TryCand = BotPending ? BotCand : TopCand;
  PickedPending = BotPending && TopPending;

  TryCand.Reason = NoCand;
  if (BotPending || TopPending) {
    PickedPending |= tryPendingCandidate(Cand, TopCand, nullptr);
  } else {
    tryCandidate(Cand, TryCand, nullptr);
  }

  if (TryCand.Reason != NoCand) {
    Cand.setBest(TryCand);
  }

  LLVM_DEBUG(dbgs() << "Picking: "; traceCandidate(Cand););

  IsTopNode = Cand.AtTop;
  return Cand.SU;
}

SUnit *GCNSchedStrategy::pickNode(bool &IsTopNode) {
  return pickNodeImpl(IsTopNode, nullptr);
}

// This function is mostly cut and pasted from GenericScheduler::pickNode().
SUnit *GCNSchedStrategy::pickNodeImpl(
    bool &IsTopNode, function_ref<SUnit *(SUnit *)> RewriteTopPick,
    function_ref<SUnit *()> PreferTopPick) {
  if (DAG->top() == DAG->bottom()) {
    assert(Top.Available.empty() && Top.Pending.empty() &&
           Bot.Available.empty() && Bot.Pending.empty() && "ReadyQ garbage");
    return nullptr;
  }
  bool PickedPending;
  SUnit *SU;
  // Set once the best top candidate would stall. From then on, pick only from
  // the candidates that can issue in the current cycle.
  bool FillStall = false;
  for (;;) {
    PickedPending = false;
    if (RegionPolicy.OnlyTopDown) {
      SU =
          pickOnlyChoice(CLOpts.scheduler_pending_queue_limit, Top, SchedModel);
      unsigned Cycle = Top.getCurrCycle();
      if (PreferTopPick)
        if (SUnit *Preferred = PreferTopPick()) {
          IsTopNode = true;
          return takeReadyPick(Preferred);
        }
      // pickOnlyChoice() moved every node with a hazard to Pending, but under a
      // buffered model Available can hold nodes that wait for an operand.
      if (FillStall && llvm::none_of(Top.Available, [Cycle](const SUnit *Node) {
            return Node->TopReadyCycle <= Cycle;
          })) {
        // Latencies and hazards expire with time, so this makes progress.
        Top.bumpCycle(Cycle + 1);
        continue;
      }
      if (!SU) {
        CandPolicy NoPolicy;
        TopCand.reset(NoPolicy);
        pickNodeFromQueue(Top, NoPolicy, DAG->getTopRPTracker(), TopCand,
                          PickedPending, /*IsBottomUp=*/false,
                          /*ReadyNowOnly=*/FillStall);
        assert(TopCand.Reason != NoCand && "failed to find a candidate");
        SU = TopCand.SU;
      }
      bool MayStall =
          PickedPending || (Top.Available.size() == 1 && !Top.Pending.empty());
      if (RetryStalledTopPick && !FillStall && MayStall &&
          SchedModel->getMicroOpBufferSize() == 1 &&
          (SU->TopReadyCycle > Cycle || Top.checkHazard(SU))) {
        DEBUG_WITH_TYPE(DEBUG_TYPE_STALL_RETRY,
                        dbgs() << "Retrying top pick at cycle " << Cycle << ": "
                               << *SU << " would stall\n");
        FillStall = true;
        continue;
      }
      DEBUG_WITH_TYPE(DEBUG_TYPE_STALL_RETRY, if (FillStall) {
        dbgs() << "Retried top pick: " << *SU << " at cycle " << Cycle
               << ' ' << *SU->getInstr();
      });
      IsTopNode = true;
    } else if (RegionPolicy.OnlyBottomUp) {
      SU =
          pickOnlyChoice(CLOpts.scheduler_pending_queue_limit, Bot, SchedModel);
      if (!SU) {
        CandPolicy NoPolicy;
        BotCand.reset(NoPolicy);
        pickNodeFromQueue(Bot, NoPolicy, DAG->getBotRPTracker(), BotCand,
                          PickedPending,
                          /*IsBottomUp=*/true);
        assert(BotCand.Reason != NoCand && "failed to find a candidate");
        SU = BotCand.SU;
      }
      IsTopNode = false;
    } else {
      SU = pickNodeBidirectional(IsTopNode, PickedPending);
    }
    if (!SU->isScheduled)
      break;
  }

  if (PickedPending) {
    unsigned ReadyCycle = IsTopNode ? SU->TopReadyCycle : SU->BotReadyCycle;
    SchedBoundary &Zone = IsTopNode ? Top : Bot;
    unsigned CurrentCycle = Zone.getCurrCycle();
    if (ReadyCycle > CurrentCycle)
      Zone.bumpCycle(ReadyCycle);

    // FIXME: checkHazard() doesn't give information about which cycle the
    // hazard will resolve so just keep bumping the cycle by 1. This could be
    // made more efficient if checkHazard() returned more details.
    while (Zone.checkHazard(SU))
      Zone.bumpCycle(Zone.getCurrCycle() + 1);

    Zone.releasePending();
  }

  return takeReadyPick(IsTopNode && RewriteTopPick ? RewriteTopPick(SU) : SU);
}

SUnit *GCNSchedStrategy::takeReadyPick(SUnit *SU) {
  if (SU->isTopReady())
    Top.removeReady(SU);
  if (SU->isBottomReady())
    Bot.removeReady(SU);

  LLVM_DEBUG(dbgs() << "Scheduling " << *SU << " " << *SU->getInstr());
  return SU;
}

void GCNSchedStrategy::schedNode(SUnit *SU, bool IsTopNode) {
  if (useGCNTrackers()) {
    MachineInstr *MI = SU->getInstr();
    IsTopNode ? DownwardTracker.advance(*MI) : UpwardTracker.recede(*MI);
  }

  return GenericScheduler::schedNode(SU, IsTopNode);
}

GCNSchedStageID GCNSchedStrategy::getCurrentStage() {
  assert(CurrentStage && CurrentStage != SchedStages.end());
  return *CurrentStage;
}

bool GCNSchedStrategy::advanceStage() {
  assert(CurrentStage != SchedStages.end());
  if (!CurrentStage)
    CurrentStage = SchedStages.begin();
  else
    CurrentStage++;

  return CurrentStage != SchedStages.end();
}

bool GCNSchedStrategy::hasNextStage() const {
  assert(CurrentStage);
  return std::next(CurrentStage) != SchedStages.end();
}

bool GCNSchedStrategy::tryPendingCandidate(SchedCandidate &Cand,
                                           SchedCandidate &TryCand,
                                           SchedBoundary *Zone) const {
  // Initialize the candidate if needed.
  if (!Cand.isValid()) {
    TryCand.Reason = NodeOrder;
    return true;
  }

  // Bias PhysReg Defs and copies to their uses and defined respectively.
  if (tryGreater(biasPhysReg(TryCand.SU, TryCand.AtTop),
                 biasPhysReg(Cand.SU, Cand.AtTop), TryCand, Cand, PhysReg))
    return TryCand.Reason != NoCand;

  // Avoid exceeding the target's limit.
  if (DAG->isTrackingPressure() &&
      tryPressure(TryCand.RPDelta.Excess, Cand.RPDelta.Excess, TryCand, Cand,
                  RegExcess, TRI, DAG->MF))
    return TryCand.Reason != NoCand;

  // Avoid increasing the max critical pressure in the scheduled region.
  if (DAG->isTrackingPressure() &&
      tryPressure(TryCand.RPDelta.CriticalMax, Cand.RPDelta.CriticalMax,
                  TryCand, Cand, RegCritical, TRI, DAG->MF))
    return TryCand.Reason != NoCand;

  bool SameBoundary = Zone != nullptr;
  if (SameBoundary) {
    TryCand.initResourceDelta(DAG, SchedModel);
    if (tryLess(TryCand.ResDelta.CritResources, Cand.ResDelta.CritResources,
                TryCand, Cand, ResourceReduce))
      return TryCand.Reason != NoCand;
    if (tryGreater(TryCand.ResDelta.DemandedResources,
                   Cand.ResDelta.DemandedResources, TryCand, Cand,
                   ResourceDemand))
      return TryCand.Reason != NoCand;
  }

  return false;
}

GCNMaxOccupancySchedStrategy::GCNMaxOccupancySchedStrategy(
    const MachineSchedContext *C, bool IsLegacyScheduler)
    : GCNSchedStrategy(C) {
  SchedStages.push_back(GCNSchedStageID::OccInitialSchedule);
  if (CLOpts.rewrite_mfma_form_sched_stage)
    SchedStages.push_back(GCNSchedStageID::RewriteMFMAForm);
  SchedStages.push_back(GCNSchedStageID::UnclusteredHighRPReschedule);
  SchedStages.push_back(GCNSchedStageID::ClusteredLowOccupancyReschedule);
  SchedStages.push_back(GCNSchedStageID::PreRARematerialize);
  if (IsLegacyScheduler)
    GCNTrackersOverride = std::nullopt;
}

GCNMaxILPSchedStrategy::GCNMaxILPSchedStrategy(const MachineSchedContext *C)
    : GCNSchedStrategy(C) {
  SchedStages.push_back(GCNSchedStageID::ILPInitialSchedule);
}

bool GCNMaxILPSchedStrategy::tryCandidate(SchedCandidate &Cand,
                                          SchedCandidate &TryCand,
                                          SchedBoundary *Zone) const {
  // Initialize the candidate if needed.
  if (!Cand.isValid()) {
    TryCand.Reason = NodeOrder;
    return true;
  }

  // Avoid spilling by exceeding the register limit.
  if (DAG->isTrackingPressure() &&
      tryPressure(TryCand.RPDelta.Excess, Cand.RPDelta.Excess, TryCand, Cand,
                  RegExcess, TRI, DAG->MF))
    return TryCand.Reason != NoCand;

  // Bias PhysReg Defs and copies to their uses and defined respectively.
  if (tryGreater(biasPhysReg(TryCand.SU, TryCand.AtTop),
                 biasPhysReg(Cand.SU, Cand.AtTop), TryCand, Cand, PhysReg))
    return TryCand.Reason != NoCand;

  bool SameBoundary = Zone != nullptr;
  if (SameBoundary) {
    // Prioritize instructions that read unbuffered resources by stall cycles.
    if (tryLess(Zone->getLatencyStallCycles(TryCand.SU),
                Zone->getLatencyStallCycles(Cand.SU), TryCand, Cand, Stall))
      return TryCand.Reason != NoCand;

    // Avoid critical resource consumption and balance the schedule.
    TryCand.initResourceDelta(DAG, SchedModel);
    if (tryLess(TryCand.ResDelta.CritResources, Cand.ResDelta.CritResources,
                TryCand, Cand, ResourceReduce))
      return TryCand.Reason != NoCand;
    if (tryGreater(TryCand.ResDelta.DemandedResources,
                   Cand.ResDelta.DemandedResources, TryCand, Cand,
                   ResourceDemand))
      return TryCand.Reason != NoCand;

    // Unconditionally try to reduce latency.
    if (tryLatency(TryCand, Cand, *Zone))
      return TryCand.Reason != NoCand;

    // Weak edges are for clustering and other constraints.
    if (tryLess(getWeakLeft(TryCand.SU, TryCand.AtTop),
                getWeakLeft(Cand.SU, Cand.AtTop), TryCand, Cand, Weak))
      return TryCand.Reason != NoCand;
  }

  // Keep clustered nodes together to encourage downstream peephole
  // optimizations which may reduce resource requirements.
  //
  // This is a best effort to set things up for a post-RA pass. Optimizations
  // like generating loads of multiple registers should ideally be done within
  // the scheduler pass by combining the loads during DAG postprocessing.
  unsigned CandZoneCluster = Cand.AtTop ? TopClusterID : BotClusterID;
  unsigned TryCandZoneCluster = TryCand.AtTop ? TopClusterID : BotClusterID;
  bool CandIsClusterSucc =
      isTheSameCluster(CandZoneCluster, Cand.SU->ParentClusterIdx);
  bool TryCandIsClusterSucc =
      isTheSameCluster(TryCandZoneCluster, TryCand.SU->ParentClusterIdx);
  if (tryGreater(TryCandIsClusterSucc, CandIsClusterSucc, TryCand, Cand,
                 Cluster))
    return TryCand.Reason != NoCand;

  // Avoid increasing the max critical pressure in the scheduled region.
  if (DAG->isTrackingPressure() &&
      tryPressure(TryCand.RPDelta.CriticalMax, Cand.RPDelta.CriticalMax,
                  TryCand, Cand, RegCritical, TRI, DAG->MF))
    return TryCand.Reason != NoCand;

  // Avoid increasing the max pressure of the entire region.
  if (DAG->isTrackingPressure() &&
      tryPressure(TryCand.RPDelta.CurrentMax, Cand.RPDelta.CurrentMax, TryCand,
                  Cand, RegMax, TRI, DAG->MF))
    return TryCand.Reason != NoCand;

  if (SameBoundary) {
    // Fall through to original instruction order.
    if ((Zone->isTop() && TryCand.SU->NodeNum < Cand.SU->NodeNum) ||
        (!Zone->isTop() && TryCand.SU->NodeNum > Cand.SU->NodeNum)) {
      TryCand.Reason = NodeOrder;
      return true;
    }
  }
  return false;
}

namespace {

static cl::opt<bool> PlumbLdsDmaCadence(
    "amdgpu-plumb-lds-dma-cadence", cl::Hidden, cl::init(false),
    cl::desc("Pace gfx950 LDS DMA loads in Plumb when the L1 hazard recognizer "
             "is enabled"));

static cl::opt<bool> PlumbLdsDmaDagSpacing(
    "amdgpu-plumb-lds-dma-dag-spacing", cl::Hidden, cl::init(false),
    cl::desc("Pace 19-load gfx950 Plumb loops with DAG dependencies"));

static cl::opt<bool> PlumbVMEMDagPacing(
    "amdgpu-plumb-vmem-dag-pacing", cl::Hidden, cl::init(false),
    cl::desc("Project the ordered gfx950 Plumb VMEM queue model into the DAG"));

static cl::opt<bool> PlumbVMEMTcpFIFO(
    "amdgpu-plumb-vmem-tcp-fifo", cl::Hidden, cl::init(true),
    cl::desc("Model a gfx950 Plumb VMEM entry FIFO and independent returns"));

static bool usePlumbTCPFIFO() {
  if (PlumbVMEMTcpFIFO.getNumOccurrences())
    return PlumbVMEMTcpFIFO;
  return !PlumbVMEMDagPacing && !PlumbLdsDmaDagSpacing &&
         !PlumbLdsDmaCadence && !AMDGPU::isCacheCapacityHazardEnabled();
}

static cl::opt<bool> PlumbVMEMTcpFIFOHeights(
    "amdgpu-plumb-vmem-tcp-fifo-heights", cl::Hidden, cl::init(false),
    cl::desc("Include VMEM entry spacing and capacity in FIFO DAG heights"));

static cl::opt<bool> PlumbVMEMLoopHeights(
    "amdgpu-plumb-vmem-tcp-fifo-loop-heights", cl::Hidden, cl::init(true),
    cl::desc("Allow FIFO height boosting in single-region self-loops"));

static cl::opt<bool> PlumbReserveDMAEntry(
    "amdgpu-plumb-reserve-dma-entry", cl::Hidden, cl::init(false),
    cl::desc("Reserve independent reads and zero initialization for loop entry"));

static cl::opt<unsigned> PlumbLoadMFMALatency(
    "amdgpu-plumb-buffer-mfma-latency", cl::Hidden, cl::init(0),
    cl::desc("Minimum buffer load to MFMA latency in self-loops"));

static cl::opt<bool> PlumbLoopReady(
    "amdgpu-plumb-loop-ready", cl::Hidden, cl::init(false),
    cl::desc("Prefer ready MFMAs in self-loops"));

static cl::opt<unsigned> PlumbVMEMDagCapacity(
    "amdgpu-plumb-vmem-dag-capacity", cl::Hidden, cl::init(8192),
    cl::desc("Modeled VMEM capacity in bytes per wave"));

static cl::opt<unsigned> PlumbVMEMDagDrain(
    "amdgpu-plumb-vmem-dag-drain", cl::Hidden, cl::init(64),
    cl::desc("Modeled L1 entry throughput in bytes per wave per scheduler "
             "cycle"));

static cl::opt<unsigned> PlumbVMEMDagQueue(
    "amdgpu-plumb-vmem-dag-queue", cl::Hidden, cl::init(2),
    cl::desc("Maximum loads queued before L1 entry"));

static cl::opt<unsigned> PlumbVMEMDagReturn(
    "amdgpu-plumb-vmem-dag-return", cl::Hidden, cl::init(264),
    cl::desc("Modeled entry to return latency in scheduler cycles "
             "(empirical gfx950 FIFO default 264, static DAG default 295)"));

static cl::opt<unsigned> PlumbVMEMDagCGReturn(
    "amdgpu-plumb-vmem-dag-cg-return", cl::Hidden, cl::init(0),
    cl::desc("Override the modeled VMEM return latency for gfx950 SC0 loads "
             "in scheduler cycles"));

static cl::opt<unsigned> PlumbVMEMDagExit(
    "amdgpu-plumb-vmem-dag-exit", cl::Hidden, cl::init(0),
    cl::desc("Artificial last VMEM load to region-exit latency in scheduler "
             "cycles"));

static cl::opt<unsigned> PlumbVMEMDagLoopWaitExit(
    "amdgpu-plumb-vmem-dag-loop-wait-exit", cl::Hidden, cl::init(0),
    cl::desc("Modeled lead time in scheduler cycles for the last marked LDS "
             "copy waited on at the top of a single-region self-loop"));

static cl::opt<bool> PlumbVMEMDagFixedBurst(
    "amdgpu-plumb-vmem-dag-fixed-burst", cl::Hidden, cl::init(false),
    cl::desc("Experiment: fixed VMEM issue bursts in the 3-stage MoE loop"));

static cl::opt<bool> PlumbPickReadyMFMA(
    "amdgpu-plumb-pick-ready-mfma", cl::Hidden, cl::init(false),
    cl::desc("Prefer a hazard-free MFMA whose DAG operands are ready now"));

static cl::opt<bool> PlumbLDSReadIssue(
    "amdgpu-plumb-lds-read-issue", cl::Hidden, cl::init(false),
    cl::desc("Model gfx950 LDS read issue and prefer LDS reads after VALU in "
             "Plumb"));

static cl::opt<bool> PlumbLDSReadTwoCycleIssue(
    "amdgpu-plumb-lds-read-two-cycle-issue", cl::Hidden, cl::init(false),
    cl::desc("Model DS reads as occupying two Plumb issue cycles on gfx950"));

static cl::opt<bool> PlumbLDSReadThreeCycleIssue(
    "amdgpu-plumb-lds-read-three-cycle-issue", cl::Hidden, cl::init(false),
    cl::desc("Model DS reads as occupying three Plumb issue cycles on gfx950"));

static unsigned getPlumbDSIssueCycles() {
  return PlumbLDSReadThreeCycleIssue ? 3 : PlumbLDSReadTwoCycleIssue ? 2 : 1;
}

static cl::opt<bool> PlumbLDSNoIssuePreference(
    "amdgpu-plumb-lds-no-issue-preference", cl::Hidden, cl::init(false),
    cl::desc("Disable LDS issue preferences without changing issue hazards"));

static cl::opt<bool> PlumbLDSSALUFiller(
    "amdgpu-plumb-lds-salu-filler", cl::Hidden, cl::init(false),
    cl::desc("Try a ready scalar ALU between consecutive Plumb LDS reads"));

static cl::opt<bool> PlumbLDSDMAIssue(
    "amdgpu-plumb-lds-dma-issue", cl::Hidden, cl::init(false),
    cl::desc("Apply the gfx950 VALU to LDS issue gap to LDS DMA loads in "
             "Plumb"));

static cl::opt<unsigned> PlumbLDSReadLatency(
    "amdgpu-plumb-lds-read-latency", cl::Hidden, cl::init(0),
    cl::desc("Minimum clocks between a gfx950 LDS read and its users in "
             "Plumb"));

static cl::opt<unsigned> PlumbLDSReadWaitLatency(
    "amdgpu-plumb-lds-read-wait-latency", cl::Hidden, cl::init(0),
    cl::desc("Minimum scheduler cycles for direct barrier edges from gfx950 "
             "Plumb DS reads to a standalone lgkmcnt(0) wait"));

static cl::opt<unsigned> PlumbMHABB33DSReadSpacing(
    "amdgpu-plumb-mha-bb33-ds-read-spacing", cl::Hidden, cl::init(0),
    cl::desc("Minimum scheduler cycles between adjacent B128 DS reads in "
             "gfx950 Plumb gluon_attn_fwd bb.33"));

static cl::opt<bool> PlumbLDSWaitSlots(
    "amdgpu-plumb-lds-wait-slots", cl::Hidden, cl::init(false),
    cl::desc("Place gfx950 LDS read waits in empty Plumb issue cycles"));

static cl::opt<unsigned> PlumbLDSReadSlack(
    "amdgpu-plumb-lds-read-slack", cl::Hidden, cl::init(0),
    cl::desc("Keep gfx950 LDS reads inside MFMA issue windows in Plumb while "
             "the first dependent MFMA is at least this many MFMAs away"));

static cl::opt<bool> PlumbPreSchedPressureRelief(
    "amdgpu-plumb-pre-sched-pressure-relief", cl::Hidden, cl::init(false),
    cl::desc("Prefer ready VGPR relief in gfx950 Plumb regions whose "
             "pre-schedule vector pressure exceeds their occupancy budget"));

static cl::opt<bool> KeepMHARegion36Schedule(
    "amdgpu-keep-mha-bb36-schedule", cl::Hidden, cl::init(false),
    cl::desc("Keep the full gfx950 Plumb pre-RA schedule of gluon_attn_fwd "
             "bb.36"));

static cl::opt<bool> PlumbForceMHARelief(
    "amdgpu-plumb-force-mha-bb33-bb36-pressure-relief", cl::Hidden,
    cl::init(false),
    cl::desc("Override the Plumb pre-schedule pressure gate in MHA bb.33 and "
             "bb.36 (requires -amdgpu-plumb-pre-sched-pressure-relief)"));

static cl::opt<unsigned> PlumbReliefMinLiveFixedVGPR(
    "amdgpu-plumb-relief-min-live-fixed-vgpr", cl::Hidden, cl::init(0),
    cl::desc("Minimum live fixed VGPR pressure for Plumb ready-VGPR relief"));

static cl::opt<bool> PlumbMHABB36IgnoreReliefFloor(
    "amdgpu-plumb-mha-bb36-ignore-relief-floor", cl::Hidden, cl::init(false),
    cl::desc("Allow ready-VGPR relief below the live floor in MHA bb.36"));

static cl::opt<bool> PlumbMHABB33DisableRelief(
    "amdgpu-plumb-mha-bb33-disable-relief", cl::Hidden, cl::init(false),
    cl::desc("Disable ready-VGPR relief in MHA bb.33"));

// These controls reproduce the selected MHA lowering. Block numbers are not
// a scheduling criterion outside these opt-in compatibility paths.
static bool isMHARegion(const MachineBasicBlock &MBB, int Number) {
  return MBB.getNumber() == Number &&
         MBB.getParent()->getName() == "gluon_attn_fwd";
}

static unsigned getPlumbReliefFloor(const MachineBasicBlock &MBB) {
  if (PlumbMHABB36IgnoreReliefFloor && isMHARegion(MBB, 36))
    return 0;
  return PlumbReliefMinLiveFixedVGPR;
}

static constexpr unsigned ClocksPerSchedCycle = 4;
static constexpr unsigned LDSWaitCycles = 64 / ClocksPerSchedCycle;

static bool isDSRead(const MachineInstr &MI) {
  return SIInstrInfo::isDS(MI) && MI.mayLoad() && !MI.mayStore();
}

static bool isPlumbSALU(const MachineInstr &MI) {
  return MI.getOpcode() != AMDGPU::ATOMIC_FENCE &&
         MI.getOpcode() != AMDGPU::ASYNCMARK && SIInstrInfo::isHWSALU(MI);
}

class PlumbMHABB33DSReadSpacingMutation final : public ScheduleDAGMutation {
public:
  void apply(ScheduleDAGInstrs *DAG) override {
    if (DAG->SUnits.empty() ||
        !isMHARegion(*DAG->SUnits.front().getInstr()->getParent(), 33))
      return;

    SUnit *Prev = nullptr;
    for (SUnit &SU : DAG->SUnits) {
      if (SU.getInstr()->getOpcode() != AMDGPU::DS_READ_B128_gfx9)
        continue;
      if (Prev) {
        SDep Dep(Prev, SDep::Barrier);
        Dep.setLatency(PlumbMHABB33DSReadSpacing);
        [[maybe_unused]] bool Added = DAG->addEdge(&SU, Dep);
        LLVM_DEBUG(dbgs() << "PLUMBDSREADSPACE SU(" << Prev->NodeNum
                          << ")->SU(" << SU.NodeNum << ") "
                          << Dep.getLatency() << ' ' << Added << '\n');
      }
      Prev = &SU;
    }
  }
};

static unsigned getPlumbVMEMLoadFootprint(const MachineInstr &MI,
                                          const SIInstrInfo &TII) {
  if (!MI.mayLoad() || SIInstrInfo::isAtomic(MI) ||
      !(SIInstrInfo::isMUBUF(MI) || SIInstrInfo::isFLATGlobal(MI)))
    return 0;

  uint64_t Bytes = 0;
  for (const MachineMemOperand *MMO : MI.memoperands()) {
    if (MMO->isAtomic())
      return 0;
    unsigned AS = MMO->getAddrSpace();
    if (!MMO->isLoad() ||
        (AS != AMDGPUAS::FLAT_ADDRESS && AS != AMDGPUAS::GLOBAL_ADDRESS &&
         AS != AMDGPUAS::BUFFER_RESOURCE))
      continue;
    auto Size = MMO->getSize();
    if (Size.hasValue() && Size.isPrecise() && !Size.isScalable())
      Bytes += Size.getValue().getFixedValue();
  }
  if (!Bytes) {
    StringRef Op = TII.getName(MI.getOpcode());
    Bytes = Op.contains("DWORDX4")   ? 16
            : Op.contains("DWORDX3") ? 12
            : Op.contains("DWORDX2") ? 8
                                     : 4;
  }
  constexpr unsigned LanesPerWave = 64;
  if (Bytes > PlumbVMEMDagCapacity / LanesPerWave)
    report_fatal_error("Plumb VMEM capacity is smaller than a load");
  return Bytes * LanesPerWave;
}

static unsigned getPlumbVMEMReturn(const MachineInstr &MI,
                                  const SIInstrInfo &TII) {
  if (PlumbVMEMDagCGReturn.getNumOccurrences()) {
    const MachineOperand *CPol = TII.getNamedOperand(MI, AMDGPU::OpName::cpol);
    if (CPol && (CPol->getImm() & AMDGPU::CPol::SC0))
      return PlumbVMEMDagCGReturn;
  }
  if (!PlumbVMEMDagReturn.getNumOccurrences() && !usePlumbTCPFIFO())
    return 295;
  return PlumbVMEMDagReturn;
}

class PlumbVMEMTcpHazardRecognizer final : public ScheduleHazardRecognizer {
  const SIInstrInfo &TII;
  struct Load {
    unsigned Entry, Return, Bytes;
  };
  SmallVector<Load, 10> Outstanding;
  unsigned Cycle = 0, NextEntry = 0;

  bool CanIssue(unsigned At) const {
    unsigned Queued = 0, InFlight = 0;
    for (const Load &L : Outstanding) {
      Queued += L.Entry > At;
      InFlight += L.Return > At;
    }
    return Queued < PlumbVMEMDagQueue &&
           InFlight < uint64_t(PlumbVMEMDagCapacity / 1024) + PlumbVMEMDagQueue;
  }

public:
  explicit PlumbVMEMTcpHazardRecognizer(const SIInstrInfo &TII) : TII(TII) {
    MaxLookAhead = 1;
  }

  HazardType getHazardType(SUnit *SU, int Stalls) override {
    assert(Stalls >= 0 && "Plumb schedules top down");
    return getPlumbVMEMLoadFootprint(*SU->getInstr(), TII) &&
                   !CanIssue(Cycle + Stalls)
               ? Hazard
               : NoHazard;
  }

  void EmitInstruction(SUnit *SU) override {
    const MachineInstr &MI = *SU->getInstr();
    unsigned Bytes = getPlumbVMEMLoadFootprint(MI, TII);
    if (!Bytes)
      return;
    assert(CanIssue(Cycle) && "VMEM FIFO overbooked");
    llvm::erase_if(Outstanding, [&](const Load &L) { return L.Return <= Cycle; });
    unsigned Entry = std::max(Cycle, NextEntry);
    for (;;) {
      uint64_t Used = Bytes;
      unsigned EarliestReturn = std::numeric_limits<unsigned>::max();
      for (const Load &L : Outstanding)
        if (L.Return > Entry) {
          Used += L.Bytes;
          EarliestReturn = std::min(EarliestReturn, L.Return);
        }
      if (Used <= PlumbVMEMDagCapacity)
        break;
      Entry = EarliestReturn;
    }
    unsigned Return = Entry + getPlumbVMEMReturn(MI, TII);
    Outstanding.push_back({Entry, Return, Bytes});
    NextEntry = Entry + divideCeil(Bytes, PlumbVMEMDagDrain.getValue());
    DEBUG_WITH_TYPE("plumb-vmem-tcp-fifo", dbgs()
        << "TCPFIFO bb." << MI.getParent()->getNumber() << ' ' << *SU
        << " bytes=" << Bytes << " issue=" << Cycle << " entry=" << Entry
        << " return=" << Return << '\n');
  }

  void AdvanceCycle() override { ++Cycle; }
  void Reset() override {
    Outstanding.clear();
    Cycle = NextEntry = 0;
  }
};

class PlumbVMEMPacingMutation final : public ScheduleDAGMutation {
  static bool isWholeSelfLoop(ScheduleDAGInstrs &DAG) {
    const MachineBasicBlock &MBB = *DAG.begin()->getParent();
    return MBB.isSuccessor(&MBB) && DAG.begin() == MBB.getFirstNonPHI() &&
           DAG.end() == MBB.getFirstTerminator();
  }

  static void reserveEntryWork(ScheduleDAGInstrs &D, const SIInstrInfo &TII,
                               ArrayRef<SUnit *> Loads) {
    const auto *BB = D.begin()->getParent();
    if (BB->isSuccessor(BB) || BB->succ_size() != 1 ||
        D.end() != BB->getFirstTerminator())
      return;
    const auto *Loop = *BB->succ_begin();
    if (!Loop->isSuccessor(Loop))
      return;

    constexpr auto Stage = AMDGPU::AsyncStages::BUFFER_GLOBAL_LOAD;
    auto HasStage = [=](const MachineInstr &MI, unsigned Op) {
      if (MI.getOpcode() != Op)
        return false;
      unsigned Idx = Op == AMDGPU::WAIT_ASYNCMARK ? 1 : 0;
      return (AMDGPU::asyncStagesFromMaskOperand(MI.getOperand(Idx).getImm()) &
              Stage) != AMDGPU::AsyncStages::NONE;
    };
    auto IsCopy = [&](const MachineInstr &MI) {
      return SIInstrInfo::mayWriteLDSThroughDMA(MI) &&
             TII.getAsyncStage(MI) == Stage;
    };
    bool HeaderWait = false;
    for (const auto &MI : *Loop) {
      if (IsCopy(MI) || HasStage(MI, AMDGPU::ASYNCMARK))
        return;
      if (HasStage(MI, AMDGPU::WAIT_ASYNCMARK)) {
        HeaderWait = MI.getOperand(0).getImm() == 0;
        break;
      }
    }
    if (!HeaderWait)
      return;

    bool Marked = false, Drained = false;
    unsigned Return = 0;
    SUnit *Last = nullptr;
    for (auto &SU : D.SUnits) {
      auto &MI = *SU.getInstr();
      if (HasStage(MI, AMDGPU::WAIT_ASYNCMARK)) {
        if (MI.getOperand(0).getImm())
          return;
        Drained = true;
        Marked = false;
        Last = nullptr;
        Return = 0;
      } else if (HasStage(MI, AMDGPU::ASYNCMARK)) {
        Marked = true;
      } else if (IsCopy(MI)) {
        if (Marked || !llvm::is_contained(Loads, &SU))
          return;
        Last = &SU;
        Return = std::max(Return, getPlumbVMEMReturn(MI, TII));
      }
    }
    if (!Drained || !Marked || !Last ||
        Return != getPlumbVMEMReturn(*Last->getInstr(), TII))
      return;

    SmallVector<SUnit *> Reads, Inits;
    unsigned Work = 0;
    for (auto &SU : D.SUnits) {
      if (SU.NodeNum <= Last->NodeNum)
        continue;
      auto &MI = *SU.getInstr();
      Work += isDSRead(MI) ? getPlumbDSIssueCycles() : 1;
      if (!D.canAddEdge(Last, &SU) || !D.canAddEdge(&SU, Last))
        continue;
      if (isDSRead(MI))
        Reads.push_back(&SU);
      else if (MI.getOpcode() == AMDGPU::AV_MOV_B32_IMM_PSEUDO &&
               SU.Succs.empty() && SU.Preds.empty() &&
               MI.getOperand(1).isImm() && MI.getOperand(1).getImm() == 0)
        Inits.push_back(&SU);
    }
    if (Work >= Return || Reads.empty() || Inits.empty())
      return;

    Reads.append(Inits);
    SDep Order(Last, SDep::Barrier);
    Order.setLatency(1);
    for (auto *SU : Reads)
      if (D.addEdge(SU, Order))
        DEBUG_WITH_TYPE("plumb-vmem-dag", dbgs()
            << "PLUMBVMEM reserve " << *Last << " -> " << *SU << '\n');
  }

  static void raiseLoadMFMALatency(ScheduleDAGInstrs &DAG) {
    if (!isWholeSelfLoop(DAG))
      return;
    for (SUnit &Consumer : DAG.SUnits) {
      if (!SIInstrInfo::isMFMA(*Consumer.getInstr()))
        continue;
      SmallVector<SDep, 4> Edges;
      for (const SDep &Pred : Consumer.Preds) {
        if (Pred.getKind() != SDep::Data || Pred.getSUnit()->isBoundaryNode() ||
            Pred.getLatency() >= PlumbLoadMFMALatency)
          continue;
        const MachineInstr &Load = *Pred.getSUnit()->getInstr();
        if (Load.getOpcode() != AMDGPU::BUFFER_LOAD_DWORDX4_OFFEN ||
            Pred.getReg() != Load.getOperand(0).getReg())
          continue;
        SDep &Data = Edges.emplace_back(Pred);
        Data.setLatency(PlumbLoadMFMALatency);
        DEBUG_WITH_TYPE("plumb-vmem-dag", dbgs()
            << "PLUMBVMEM load to MFMA " << *Pred.getSUnit() << " -> " << Consumer
            << " " << Pred.getLatency() << "->" << Data.getLatency() << '\n');
      }
      for (const SDep &Data : Edges)
        Consumer.addPred(Data);
    }
  }

  static void raiseFIFOHeights(ArrayRef<SUnit *> Loads, ArrayRef<unsigned> Bytes,
                               const SIInstrInfo &TII) {
    SmallVector<unsigned, 32> Base, FirstFitting;
    uint64_t LiveBytes = 0;
    unsigned First = 0;
    for (unsigned I = 0; I < Loads.size(); ++I) {
      if (Bytes[I] > PlumbVMEMDagCapacity)
        return;
      Base.push_back(Loads[I]->getHeight());
      LiveBytes += Bytes[I];
      while (LiveBytes > PlumbVMEMDagCapacity)
        LiveBytes -= Bytes[First++];
      FirstFitting.push_back(First);
    }

    const unsigned N = Loads.size(), Q = PlumbVMEMDagQueue;
    const uint64_t Slots = uint64_t(PlumbVMEMDagCapacity / 1024) + Q;
    const unsigned Drain = PlumbVMEMDagDrain;
    const unsigned Return = getPlumbVMEMReturn(*Loads.front()->getInstr(), TII);
    const bool Uniform = llvm::all_of(Loads, [&](SUnit *SU) {
      return getPlumbVMEMReturn(*SU->getInstr(), TII) == Return;
    });
    SmallVector<unsigned, 32> Floor = Base;
    SmallVector<unsigned, 32> Entry(Uniform ? N : 0);
    for (unsigned I = N; I-- > 0;) {
      if (Uniform) {
        // Entry I frees a queue slot for issue I+Q.
        if (Q < N - I) {
          Entry[I] = std::max(Entry[I], Floor[I + Q]);
          if (Slots < N - I)
            Entry[I] = std::max(Entry[I], Floor[I + Slots] + Return);
          if (I) {
            unsigned Gap = divideCeil(Bytes[I - 1], Drain);
            Entry[I - 1] = std::max(Entry[I - 1], Entry[I] + Gap);
          }
          if (FirstFitting[I]) {
            unsigned K = FirstFitting[I] - 1;
            Entry[K] = std::max(Entry[K], Entry[I] + Return);
          }
        }
        Floor[I] = std::max(Floor[I], Entry[I]);
        if (I)
          Floor[I - 1] = std::max(Floor[I - 1], Floor[I] + 1);
      } else {
        // Mixed return latencies can retire out of order.
        if (I + 1 < N) {
          unsigned Gap = divideCeil(Bytes[I], Drain);
          Floor[I] = std::max(Floor[I], Floor[I + 1] + Gap);
        }
        if (FirstFitting[I]) {
          unsigned K = FirstFitting[I] - 1;
          unsigned Delay = getPlumbVMEMReturn(*Loads[K]->getInstr(), TII);
          Floor[K] = std::max(Floor[K], Floor[I] + Delay);
        }
      }
      Loads[I]->setHeightToAtLeast(Floor[I]);
      DEBUG_WITH_TYPE("plumb-vmem-tcp-fifo-heights", dbgs()
          << "TCPFIFO height " << *Loads[I] << ' ' << Base[I] << " -> "
          << Loads[I]->getHeight() << '\n');
    }
  }

  static void addLoopWaitExitEdge(ScheduleDAGInstrs &DAG,
                                  const SIInstrInfo &TII) {
    const MachineBasicBlock &MBB = *DAG.begin()->getParent();
    if (!MBB.isSuccessor(&MBB) || DAG.begin() != MBB.getFirstNonPHI() ||
        DAG.end() != MBB.getFirstTerminator())
      return;

    constexpr auto Stage = AMDGPU::AsyncStages::BUFFER_GLOBAL_LOAD;
    auto HasStage = [=](const MachineOperand &Mask) {
      return (AMDGPU::asyncStagesFromMaskOperand(Mask.getImm()) & Stage) !=
             AMDGPU::AsyncStages::NONE;
    };
    bool HeaderWait = false;
    bool SawGroup = false;
    SUnit *Pending = nullptr, *LastMarked = nullptr;
    for (SUnit &SU : DAG.SUnits) {
      const MachineInstr &MI = *SU.getInstr();
      if (MI.getOpcode() == AMDGPU::WAIT_ASYNCMARK &&
          MI.getOperand(0).getImm() == 0 && HasStage(MI.getOperand(1))) {
        if (SawGroup)
          LastMarked = nullptr;
        else
          HeaderWait = true;
      } else if (MI.getOpcode() == AMDGPU::ASYNCMARK &&
                 HasStage(MI.getOperand(0))) {
        SawGroup = true;
        if (Pending)
          LastMarked = std::exchange(Pending, nullptr);
      } else if (TII.getAsyncStage(MI) == Stage &&
                 SIInstrInfo::mayWriteLDSThroughDMA(MI)) {
        SawGroup = true;
        Pending = &SU;
      }
    }
    if (!HeaderWait || !LastMarked || Pending)
      return;

    SDep Dep(LastMarked, SDep::Artificial);
    Dep.setLatency(PlumbVMEMDagLoopWaitExit);
    DAG.ExitSU.addPred(Dep);
    DEBUG_WITH_TYPE("plumb-vmem-dag", dbgs()
        << "PLUMBVMEM loop wait exit " << MBB.getNumber() << ' ' << *LastMarked
        << " latency=" << Dep.getLatency() << '\n');
  }

  static void addExitEdges(ScheduleDAGInstrs *DAG, SUnit *Last,
                           const SIInstrInfo &TII) {
    if (PlumbVMEMDagExit) {
      // Influence priority without adding a wait or changing user latency.
      SDep Dep(Last, SDep::Artificial);
      Dep.setLatency(PlumbVMEMDagExit);
      DAG->ExitSU.addPred(Dep);
    }
    if (PlumbVMEMDagLoopWaitExit)
      addLoopWaitExitEdge(*DAG, TII);
  }

public:
  void apply(ScheduleDAGInstrs *DAG) override {
    if (!PlumbVMEMDagCapacity || !PlumbVMEMDagDrain || !PlumbVMEMDagQueue ||
        PlumbVMEMDagReturn > 65535 || PlumbVMEMDagCGReturn > 65535 ||
        PlumbVMEMDagExit > 65535 || PlumbVMEMDagLoopWaitExit > 65535 ||
        PlumbLoadMFMALatency > 65535)
      report_fatal_error("Invalid Plumb VMEM DAG pacing parameters");
    const auto &TII = *DAG->MF.getSubtarget<GCNSubtarget>().getInstrInfo();
    SmallVector<SUnit *, 32> Loads;
    SmallVector<unsigned, 32> Bytes;
    for (SUnit &SU : DAG->SUnits) {
      if (unsigned Size = getPlumbVMEMLoadFootprint(*SU.getInstr(), TII)) {
        Loads.push_back(&SU);
        Bytes.push_back(Size);
      }
    }
    if (Loads.empty())
      return;

    // The projection can need quadratic storage in the number of loads.
    // Keep it bounded even for very large straight-line regions.
    constexpr unsigned MaxProjectedLoads = 256;
    if (!usePlumbTCPFIFO() && Loads.size() > MaxProjectedLoads) {
      DEBUG_WITH_TYPE("plumb-vmem-dag", dbgs()
          << "PLUMBVMEM skip: too many loads to project\n");
      return;
    }

    // Check every reverse path before adding the input-order chain. Checking
    // only adjacent pairs would miss cycles involving multiple new edges.
    for (unsigned I = 1; I < Loads.size(); ++I)
      for (unsigned J = 0; J < I; ++J)
        if (!DAG->canAddEdge(Loads[I], Loads[J])) {
          // In FIFO mode the recognizer can still pace the legal order the
          // scheduler selects. Do not impose an input-order chain here.
          if (usePlumbTCPFIFO()) {
            DEBUG_WITH_TYPE("plumb-vmem-tcp-fifo", dbgs()
                << "TCPFIFO DAG conflicts with input order; pace selected order\n");
          } else {
            DEBUG_WITH_TYPE("plumb-vmem-dag", dbgs()
                << "PLUMBVMEM skip: DAG conflicts with input order\n");
          }
          return;
        }

    // Throwaway fixed-burst experiment for the consumer-ordered MoE loop.
    // Separate the 11 async copies (A, A-scale, B-scale) from the 8 B loads.
    const MachineBasicBlock &MBB = *Loads.front()->getInstr()->getParent();
    if (usePlumbTCPFIFO()) {
      // The hazard recognizer determines where loads can actually issue.
      for (unsigned I = 1; I < Loads.size(); ++I) {
        SDep Dep(Loads[I - 1], SDep::Barrier);
        Dep.setLatency(1);
        bool Added = DAG->addEdge(Loads[I], Dep);
        assert(Added && "Verified order must admit a forward pacing edge");
        (void)Added;
      }
      addExitEdges(DAG, Loads.back(), TII);
      if (PlumbLoadMFMALatency)
        raiseLoadMFMALatency(*DAG);
      if (PlumbReserveDMAEntry)
        reserveEntryWork(*DAG, TII, Loads);
      if (PlumbVMEMTcpFIFOHeights &&
          (PlumbVMEMLoopHeights || !isWholeSelfLoop(*DAG)))
        raiseFIFOHeights(Loads, Bytes, TII);
      return;
    }

    if (PlumbVMEMDagFixedBurst && Loads.size() == 38 &&
        MBB.isSuccessor(&MBB) && DAG->MF.getName() == "moe_gemm1_a8w4_3stage") {
      constexpr unsigned Step = 10, Period = 256;
      constexpr unsigned AsyncCopies = 11, DirectLoads = 8;
      constexpr unsigned AfterCopies = Period - (AsyncCopies - 1) * Step;
      constexpr unsigned AfterDirect = Period - (DirectLoads - 1) * Step;
      for (unsigned I = 1; I < Loads.size(); ++I) {
        unsigned Slot = I % (AsyncCopies + DirectLoads);
        unsigned Gap = Slot == AsyncCopies ? AfterCopies
                       : Slot == 0         ? AfterDirect
                                           : Step;
        SDep Dep(Loads[I - 1], SDep::Barrier);
        Dep.setLatency(Gap);
        bool Added = DAG->addEdge(Loads[I], Dep);
        assert(Added && "Verified order must admit a forward pacing edge");
        (void)Added;
        DEBUG_WITH_TYPE("plumb-vmem-dag", dbgs()
            << "PLUMBVMEM fixed burst " << MBB.getNumber() << ' '
            << *Loads[I - 1] << "->" << *Loads[I] << " latency=" << Gap
            << '\n');
      }
      // The first load of the next iteration cannot be a node in this DAG.
      SDep ExitDep(Loads.back(), SDep::Artificial);
      ExitDep.setLatency(AfterDirect);
      DAG->ExitSU.addPred(ExitDep);
      DEBUG_WITH_TYPE("plumb-vmem-dag", dbgs()
          << "PLUMBVMEM fixed burst exit " << MBB.getNumber() << ' '
          << *Loads.back() << " latency=" << ExitDep.getLatency() << '\n');
      return;
    }

    const unsigned Q = PlumbVMEMDagQueue;
    const uint64_t Slots = uint64_t(PlumbVMEMDagCapacity / 1024) + Q;
    // Entry[I][J] bounds L1 entry(I) relative to issue(J); Retire[I][J]
    // bounds when all loads through I have returned for ordered reclamation.
    using Bounds = SmallVector<unsigned, 0>;
    std::vector<Bounds> Entry, Retire;
    auto Merge = [](SmallVectorImpl<unsigned> &Into, const Bounds &From,
                    unsigned Delay = 0) {
      for (unsigned J = 0; J < From.size(); ++J)
        Into[J] = std::max(Into[J], From[J] + Delay);
    };
    for (auto [SU, Size] : zip(Loads, Bytes))
      DEBUG_WITH_TYPE("plumb-vmem-dag", dbgs() << "PLUMBVMEM load " << *SU
                                               << " bytes=" << Size << '\n');
    for (unsigned I = 0; I < Loads.size(); ++I) {
      SmallVector<unsigned, 32> Issue(I, 0);
      if (I >= Q)
        Merge(Issue, Entry[I - Q]);
      if (I >= Slots)
        Merge(Issue, Retire[I - Slots]);
      if (I)
        Issue[I - 1] = std::max(1u, Issue[I - 1]);
      for (unsigned J = 0; J < I; ++J) {
        unsigned Lat = Issue[J];
        // The adjacent one-cycle chain already enforces a gap of I - J.
        if (J + 1 != I && Lat <= I - J)
          continue;
        SDep Dep(Loads[J], SDep::Barrier);
        Dep.setLatency(Lat);
        bool Added = DAG->addEdge(Loads[I], Dep);
        assert(Added && "Verified order must admit a forward pacing edge");
        (void)Added;
        DEBUG_WITH_TYPE("plumb-vmem-dag", dbgs()
            << "PLUMBVMEM edge " << *Loads[J] << "->" << *Loads[I]
            << " latency=" << Lat << '\n');
      }

      Bounds E(I + 1, 0);
      if (I)
        Merge(E, Entry[I - 1],
              divideCeil(Bytes[I - 1], PlumbVMEMDagDrain.getValue()));
      uint64_t Used = Bytes[I];
      for (unsigned K = I; K != 0;) {
        if ((Used += Bytes[--K]) > PlumbVMEMDagCapacity) {
          Merge(E, Retire[K]);
          break;
        }
      }
      Bounds R(I + 1, 0);
      Merge(R, E, getPlumbVMEMReturn(*Loads[I]->getInstr(), TII));
      if (I)
        Merge(R, Retire.back());
      Entry.push_back(std::move(E));
      Retire.push_back(std::move(R));
    }
    addExitEdges(DAG, Loads.back(), TII);
  }
};

class PlumbLDSDMASpacingMutation : public ScheduleDAGMutation {
  const MachineLoopInfo &MLI;

public:
  explicit PlumbLDSDMASpacingMutation(const MachineLoopInfo &MLI) : MLI(MLI) {}

  void apply(ScheduleDAGInstrs *DAG) override {
    if (DAG->SUnits.empty() ||
        !MLI.getLoopFor(DAG->SUnits.front().getInstr()->getParent()))
      return;

    SmallVector<SUnit *, 19> Loads;
    for (SUnit &SU : DAG->SUnits)
      if (SU.getInstr()->mayLoad() &&
          SIInstrInfo::mayWriteLDSThroughDMA(*SU.getInstr()))
        Loads.push_back(&SU);

    if (Loads.size() != 19)
      return;

    for (unsigned I = 1; I < Loads.size(); ++I) {
      SDep Dep(Loads[I - 1], SDep::Barrier);
      Dep.setLatency(I == 9 ? 128 : 16);
      DAG->addEdge(Loads[I], Dep);
    }

    SDep ExitDep(Loads.back(), SDep::Artificial);
    ExitDep.setLatency(400);
    DAG->ExitSU.addPred(ExitDep);
  }
};

class PlumbLDSDMALatencyMutation : public ScheduleDAGMutation {
public:
  void apply(ScheduleDAGInstrs *DAG) override {
    for (SUnit &SU : DAG->SUnits) {
      const MachineInstr &MI = *SU.getInstr();
      if (!MI.mayLoad() || !SIInstrInfo::mayWriteLDSThroughDMA(MI))
        continue;

      SU.Latency = 750;
      SDep ExitDep(&SU, SDep::Artificial);
      ExitDep.setLatency(SU.Latency - 1);
      DAG->ExitSU.addPred(ExitDep);
    }
  }
};

class PlumbLDSReadLatencyMutation : public ScheduleDAGMutation {
public:
  void apply(ScheduleDAGInstrs *DAG) override {
    unsigned Latency = divideCeil(PlumbLDSReadLatency, ClocksPerSchedCycle);
    for (SUnit &SU : DAG->SUnits) {
      for (SDep &Pred : SU.Preds) {
        SUnit *Read = Pred.getSUnit();
        if (Pred.getKind() != SDep::Data || Read->isBoundaryNode() ||
            !isDSRead(*Read->getInstr()) || Pred.getLatency() >= Latency)
          continue;
        Pred.setLatency(Latency);
        for (SDep &Succ : Read->Succs)
          if (Succ.getSUnit() == &SU && Succ.getKind() == SDep::Data)
            Succ.setLatency(Latency);
        Read->Latency = std::max<unsigned>(Read->Latency, Latency);
        Read->setHeightDirty();
        SU.setDepthDirty();
      }
    }
  }
};

class PlumbLDSReadWaitLatencyMutation final : public ScheduleDAGMutation {
public:
  void apply(ScheduleDAGInstrs *DAG) override {
    auto IV = AMDGPU::getIsaVersion(DAG->MF.getSubtarget<GCNSubtarget>().getCPU());
    auto LgkmZero = AMDGPU::encodeLgkmcnt(IV, AMDGPU::getWaitcntBitMask(IV), 0);
    for (SUnit &SU : DAG->SUnits) {
      const MachineInstr &MI = *SU.getInstr();
      if (MI.getOpcode() != AMDGPU::S_WAITCNT || !MI.getOperand(0).isImm() ||
          MI.getOperand(0).getImm() != LgkmZero)
        continue;

      SmallVector<SDep, 16> Edges;
      for (SDep Pred : SU.Preds) {
        SUnit *Read = Pred.getSUnit();
        if (!Pred.isBarrier() || Read->isBoundaryNode() ||
            !isDSRead(*Read->getInstr()) ||
            Pred.getLatency() >= PlumbLDSReadWaitLatency)
          continue;
        Pred.setLatency(PlumbLDSReadWaitLatency);
        Edges.push_back(Pred);
      }
      for (const SDep &Dep : Edges)
        SU.addPred(Dep);
    }
  }
};

class PlumbMFMAOrderMutation : public ScheduleDAGMutation {
public:
  void apply(ScheduleDAGInstrs *DAG) override {
    SUnit *PrevMFMA = nullptr;
    for (SUnit &SU : DAG->SUnits) {
      if (!SIInstrInfo::isMFMA(*SU.getInstr()))
        continue;

      if (PrevMFMA) {
        // Keep the pass-count latency even if a data dependency exists.
        SDep Dep(PrevMFMA, SDep::Barrier);
        Dep.setLatency(PrevMFMA->Latency);
        DAG->addEdge(&SU, Dep);
      }
      PrevMFMA = &SU;
    }
  }
};

} // namespace

namespace llvm {

class PlumbLDSReadHazardRecognizer final : public ScheduleHazardRecognizer {
  static constexpr unsigned ClockCyclesPerSchedCycle = 4;
  static constexpr unsigned VALUToLDSGap = 8;
  static constexpr unsigned LDSReturnLatency = 35;
  static constexpr unsigned MaxReadsInFlight = 6;
  static constexpr unsigned LDSFIFOSize = 4; // One wave per SIMD.

  struct ReadTiming {
    unsigned ServiceStart;
    unsigned DataReady;
  };

  const SIInstrInfo &TII;
  const GCNHazardRecognizer &CoExecHazard;
  SmallVector<ReadTiming, MaxReadsInFlight> Reads;
  unsigned Cycle = 0;
  unsigned VALUReadReady = 0;
  unsigned MFMAReadReady = 0;
  unsigned LDSFree = 0;
  unsigned PreferredReads = 0;
  const SUnit *LastIssued = nullptr;
  SUnit *DeferredRead = nullptr;
  unsigned DeferredCycle = 0;
  unsigned WindowEnd = 0;
  unsigned NumIssuedMFMAs = 0;
  SmallVector<const SUnit *> MFMAs;
  DenseMap<const SUnit *, unsigned> FirstMFMAUser;

  static unsigned getReadServiceCycles(StringRef Opcode) {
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

  static unsigned getVALUIssueCycles(StringRef Opcode) {
    if (Opcode.starts_with("V_EXP_") || Opcode.starts_with("V_LOG_") ||
        Opcode.starts_with("V_RCP_") || Opcode.starts_with("V_RSQ_") ||
        Opcode.starts_with("V_SQRT_") || Opcode.contains("PERMLANE") ||
        Opcode.starts_with("V_MUL_LO_U32") || Opcode.starts_with("V_MAD_U64"))
      return 8;
    return ClockCyclesPerSchedCycle;
  }

  bool canIssueRead(unsigned AtCycle) const {
    if (AtCycle < std::max(VALUReadReady, MFMAReadReady))
      return false;
    return llvm::count_if(Reads,
                          [=](ReadTiming R) { return R.DataReady > AtCycle; }) <
               MaxReadsInFlight &&
           llvm::count_if(
               Reads, [=](ReadTiming R) { return R.ServiceStart > AtCycle; }) <
               LDSFIFOSize;
  }

  void findFirstMFMAUsers(const ScheduleDAGMI &DAG) {
    for (const SUnit &SU : DAG.SUnits)
      if (SIInstrInfo::isMFMA(*SU.getInstr()))
        MFMAs.push_back(&SU);

    constexpr unsigned None = std::numeric_limits<unsigned>::max();
    SmallVector<unsigned> First(DAG.SUnits.size(), None);
    unsigned NextMFMA = MFMAs.size();
    for (const SUnit &SU : reverse(DAG.SUnits)) {
      unsigned &User = First[SU.NodeNum];
      if (SIInstrInfo::isMFMA(*SU.getInstr())) {
        User = --NextMFMA;
        continue;
      }
      for (const SDep &Succ : SU.Succs) {
        const SUnit *S = Succ.getSUnit();
        if (!S->isBoundaryNode() && !Succ.isWeak())
          User =
              std::min(User, S->NodeNum > SU.NodeNum ? First[S->NodeNum] : 0);
      }
      if (User != None && isDSRead(*SU.getInstr()))
        FirstMFMAUser[&SU] = User;
    }
  }

  /// A read outside the MFMA issue window delays the next MFMA unless that MFMA
  /// is only waiting for latency.
  bool shouldWaitForMFMA(const SUnit *SU, unsigned AtCycle) const {
    if (!NumIssuedMFMAs || NumIssuedMFMAs == MFMAs.size() ||
        AtCycle < WindowEnd)
      return false;
    auto It = FirstMFMAUser.find(SU);
    if (It == FirstMFMAUser.end() ||
        It->second < NumIssuedMFMAs + PlumbLDSReadSlack)
      return false;
    const SUnit *Next = MFMAs[NumIssuedMFMAs];
    return Next->NumPredsLeft ||
           Next->TopReadyCycle * ClockCyclesPerSchedCycle <=
               AtCycle + ClockCyclesPerSchedCycle;
  }

public:
  PlumbLDSReadHazardRecognizer(const SIInstrInfo &TII,
                              const GCNHazardRecognizer &CoExecHazard,
                              const ScheduleDAGMI &DAG)
      : TII(TII), CoExecHazard(CoExecHazard) {
    MaxLookAhead = divideCeil(LDSReturnLatency + 16, ClockCyclesPerSchedCycle);
    if (PlumbLDSReadSlack)
      findFirstMFMAUsers(DAG);
  }

  bool prefersRead() const {
    return !PlumbLDSNoIssuePreference && PreferredReads;
  }

  const SUnit *getLastIssued() const { return LastIssued; }

  void deferRead(SUnit *SU, unsigned NextCycle) {
    DeferredRead = SU;
    DeferredCycle = NextCycle;
  }

  std::pair<SUnit *, unsigned> takeDeferredRead() {
    return {std::exchange(DeferredRead, nullptr), DeferredCycle};
  }

  HazardType getHazardType(SUnit *SU, int Stalls) override {
    assert(Stalls >= 0 && "Plumb schedules top down");
    unsigned AtCycle = Cycle + Stalls * ClockCyclesPerSchedCycle;
    const MachineInstr &MI = *SU->getInstr();
    if (PlumbLDSDMAIssue && MI.mayLoad() &&
        SIInstrInfo::mayWriteLDSThroughDMA(MI))
      return AtCycle < std::max(VALUReadReady, MFMAReadReady) ? Hazard
                                                              : NoHazard;
    return isDSRead(MI) &&
                   (!canIssueRead(AtCycle) || shouldWaitForMFMA(SU, AtCycle))
               ? Hazard
               : NoHazard;
  }

  void EmitInstruction(SUnit *SU) override {
    const MachineInstr &MI = *SU->getInstr();
    if (PlumbLDSSALUFiller)
      LastIssued = SU;
    if (isDSRead(MI)) {
      unsigned Start = std::max(Cycle, LDSFree);
      LDSFree = Start + getReadServiceCycles(TII.getName(MI.getOpcode()));
      Reads.push_back({Start, LDSFree + LDSReturnLatency});
      if (PreferredReads)
        --PreferredReads;
      return;
    }

    bool IsMFMA = SIInstrInfo::isMFMA(MI);
    // A COPY that is lowered to a vector move also needs the gap.
    bool IsVALU =
        SIInstrInfo::isVALU(MI, /*AllowLDSDMA=*/false) ||
        (MI.isCopy() && AMDGPU::classifyFlavor(MI, TII) ==
                            AMDGPU::InstructionFlavor::SingleCycleVALU);
    if (!IsMFMA && IsVALU) {
      VALUReadReady = Cycle + getVALUIssueCycles(TII.getName(MI.getOpcode())) +
                      VALUToLDSGap;
      if (CoExecHazard.emittedUnpackedVALU())
        VALUReadReady += ClockCyclesPerSchedCycle;
      PreferredReads = 2;
      return;
    }

    // Fill a blocked issue slot before the first preferred read.
    if (PreferredReads && (PreferredReads == 1 || canIssueRead(Cycle)))
      PreferredReads = 0;
    if (IsMFMA) {
      MFMAReadReady = Cycle + 8;
      WindowEnd = Cycle + SU->Latency * ClockCyclesPerSchedCycle;
      ++NumIssuedMFMAs;
    }
  }

  void AdvanceCycle() override {
    Cycle += ClockCyclesPerSchedCycle;
    llvm::erase_if(Reads, [&](ReadTiming R) { return R.DataReady <= Cycle; });
  }

  void Reset() override {
    Reads.clear();
    Cycle = VALUReadReady = MFMAReadReady = LDSFree = PreferredReads = 0;
    LastIssued = nullptr;
    DeferredRead = nullptr;
    DeferredCycle = WindowEnd = NumIssuedMFMAs = 0;
  }
};

} // namespace llvm

GCNPlumbSchedStrategy::GCNPlumbSchedStrategy(const MachineSchedContext *C)
    : GCNSchedStrategy(C) {
  SchedStages.push_back(GCNSchedStageID::ILPInitialSchedule);
  RetryStalledTopPick = true;
}

static bool shouldPreferPlumbVGPRRelief(ScheduleDAGMI &DAG,
                                       unsigned ArchBank, unsigned AccBank) {
  const auto &ST = DAG.MF.getSubtarget<GCNSubtarget>();
  const auto &MFI = *DAG.MF.getInfo<SIMachineFunctionInfo>();
  const unsigned Waves = MFI.getWavesPerEU().first;
  const unsigned TotalBudget =
      ST.getMaxNumVGPRs(Waves, MFI.getDynamicVGPRBlockSize());
  const unsigned ArchBudget = std::min(ArchBank, TotalBudget);
  const unsigned AccBudget = std::min(AccBank, TotalBudget);

  auto Begin = DAG.begin(), End = DAG.end();
  unsigned ArchPeak = 0, AccPeak = 0, TotalPeak = 0;
  auto Record = [&](const GCNRegPressure &RP) {
    // Track the fixed banks and the combined allocation independently.
    // Flexible AVGPR lanes count only toward the combined budget.
    ArchPeak = std::max(ArchPeak, RP.getNumRegs(GCNRegPressure::VGPR));
    AccPeak = std::max(AccPeak, RP.getNumRegs(GCNRegPressure::AGPR));
    auto [V, A] = RP.getBankedVGPRNum(ArchBank, AccBank);
    TotalPeak =
        std::max(TotalPeak, GCNRegPressure::getBankedUnifiedVGPRNum(V, A));
  };
  GCNUpwardRPTracker RPT(*DAG.getLIS());
  RPT.reset(*skipDebugInstructionsBackward(std::prev(End), Begin));
  Record(RPT.getPressure());
  RPT.setPressureCallback(Record);
  for (auto I = End; I != Begin;)
    RPT.recede(*--I);

  bool Excess =
      ArchPeak > ArchBudget || AccPeak > AccBudget || TotalPeak > TotalBudget;
  const auto &MBB = *Begin->getParent();
  const bool Disable = PlumbMHABB33DisableRelief && isMHARegion(MBB, 33);
  const bool Force = PlumbForceMHARelief &&
                     (isMHARegion(MBB, 33) || isMHARegion(MBB, 36));
  const bool Enable = !Disable && (Excess || Force);
  DEBUG_WITH_TYPE("plumb-pressure-relief", {
    dbgs() << DAG.MF.getName() << ":%bb." << MBB.getNumber()
           << ": waves/EU=" << Waves << " VGPR=" << ArchPeak << '/' << ArchBudget
           << " AGPR=" << AccPeak << '/' << AccBudget << " combined="
           << TotalPeak << '/' << TotalBudget << " relief=" << Enable;
    if (Disable)
      dbgs() << " disabled=1";
    else if (Force)
      dbgs() << " forced=1";
    dbgs() << '\n';
  });
  return Enable;
}

void GCNPlumbSchedStrategy::initialize(ScheduleDAGMI *DAG) {
  GCNSchedStrategy::initialize(DAG);
  const auto &ST = DAG->MF.getSubtarget<GCNSubtarget>();
  // Plumb only runs the initial scheduling stage, so the region is still in
  // input order here. Freeze the decision before making any picks.
  PreferVGPRRelief = PlumbPreSchedPressureRelief && ST.hasGFX950Insts() &&
                     DAG->getLIS() && DAG->begin() != DAG->end() &&
                     shouldPreferPlumbVGPRRelief(*DAG, ArchVGPRBankLimit,
                                                AGPRBankLimit);
  VGPRReliefFloor =
      PreferVGPRRelief ? getPlumbReliefFloor(*DAG->begin()->getParent()) : 0;
  // The floor needs the bank-aware tracker even when the generic tracker
  // provides the normal candidate pressure deltas.
  if (VGPRReliefFloor && !useGCNTrackers()) {
    auto First = skipDebugInstructionsForward(DAG->begin(), DAG->end());
    DownwardTracker.reset(DAG->MRI, getLiveRegsBefore(*First, *DAG->getLIS()));
  }
  CoExecHazard = nullptr;
  if (GCNHazardRecognizer::supportsCoExecWindowModel(ST)) {
    auto Recognizer = std::make_unique<GCNHazardRecognizer>(
        DAG->MF, GCNHazardRecognizer::OperatingMode::Plumb);
    CoExecHazard = Recognizer.get();
    Top.HazardRec = std::move(Recognizer);
  }

  LGKMCycles.clear();
  ReadIndex.clear();
  WaitSlots.clear();
  NumWaited = NextFreeCycle = 0;
  LastMI = nullptr;
  PlaceLDSWaits = PlumbLDSWaitSlots && ST.hasGFX950Insts();

  LDSReadHazard = nullptr;
  if (PlumbLDSReadIssue && ST.hasGFX950Insts()) {
    auto Recognizer = std::make_unique<PlumbLDSReadHazardRecognizer>(
        *ST.getInstrInfo(), *CoExecHazard, *DAG);
    LDSReadHazard = Recognizer.get();
    auto Multi = std::make_unique<MultiHazardRecognizer>();
    Multi->AddHazardRecognizer(std::move(Top.HazardRec));
    Multi->AddHazardRecognizer(std::move(Recognizer));
    Top.HazardRec = std::move(Multi);
  }

  if (ST.hasGFX950Insts() && usePlumbTCPFIFO()) {
    auto Multi = std::make_unique<MultiHazardRecognizer>();
    Multi->AddHazardRecognizer(std::move(Top.HazardRec));
    Multi->AddHazardRecognizer(
        std::make_unique<PlumbVMEMTcpHazardRecognizer>(*ST.getInstrInfo()));
    Top.HazardRec = std::move(Multi);
    return;
  }
  if (PlumbLdsDmaDagSpacing || (PlumbVMEMDagPacing && ST.hasGFX950Insts()))
    return;
  auto *L1 = AMDGPU::addCacheCapacityHazardRecognizer(Top.HazardRec, ST);
  if (L1 && PlumbLdsDmaCadence && ST.hasGFX950Insts())
    L1->setLdsDmaCadence(16, 8, {144, 166});
}

void GCNPlumbSchedStrategy::initPolicy(MachineBasicBlock::iterator Begin,
                                       MachineBasicBlock::iterator End,
                                       unsigned NumRegionInstrs) {
  GCNSchedStrategy::initPolicy(Begin, End, NumRegionInstrs);
  RegionPolicy.OnlyTopDown = true;
  RegionPolicy.OnlyBottomUp = false;
}

void GCNPlumbSchedStrategy::addPreIGLPMutations(ScheduleDAGMI &DAG) const {
  // The IGLP group solver must see the required DS read order.
  if (PlumbMHABB33DSReadSpacing &&
      DAG.MF.getSubtarget<GCNSubtarget>().hasGFX950Insts())
    DAG.addMutation(std::make_unique<PlumbMHABB33DSReadSpacingMutation>());
}

void GCNPlumbSchedStrategy::addPostIGLPMutations(ScheduleDAGMI &DAG) const {
  DAG.addMutation(std::make_unique<PlumbMFMAOrderMutation>());
  if (!DAG.MF.getSubtarget<GCNSubtarget>().hasGFX950Insts())
    return;

  if (PlumbLDSReadLatency)
    DAG.addMutation(std::make_unique<PlumbLDSReadLatencyMutation>());
  if (PlumbLDSReadWaitLatency)
    DAG.addMutation(std::make_unique<PlumbLDSReadWaitLatencyMutation>());

  if (PlumbVMEMDagPacing || usePlumbTCPFIFO()) {
    DAG.addMutation(std::make_unique<PlumbVMEMPacingMutation>());
  } else if (PlumbLdsDmaDagSpacing) {
    if (Context->MLI)
      DAG.addMutation(
          std::make_unique<PlumbLDSDMASpacingMutation>(*Context->MLI));
  } else {
    DAG.addMutation(std::make_unique<PlumbLDSDMALatencyMutation>());
  }
}

void GCNPlumbSchedStrategy::advanceToPlumbBufferSlot(SUnit *SU) {
  if (!CoExecHazard || !CoExecHazard->needsPlumbBufferSlot(*SU->getInstr()))
    return;

  // A buffered pick can pass the slot check before its DAG operands are
  // ready. Check again at the cycle when it can actually issue.
  if (SU->TopReadyCycle > Top.getCurrCycle())
    Top.bumpCycle(SU->TopReadyCycle);
  while (Top.checkHazard(SU)) {
    LLVM_DEBUG(dbgs() << "PLUMB buffer recheck c" << Top.getCurrCycle() << ' '
                      << *SU << '\n');
    Top.bumpCycle(Top.getCurrCycle() + 1);
  }
}

void GCNPlumbSchedStrategy::placeLDSWait(SUnit *SU) {
  MachineInstr *MI = SU->getInstr();
  unsigned Cycle = std::max(Top.getCurrCycle(), SU->TopReadyCycle);
  for (; NextFreeCycle < Cycle; ++NextFreeCycle)
    WaitSlots.push_back({NextFreeCycle, LGKMCycles.size(), LastMI, MI});

  unsigned NumNeeded = 0;
  for (const SDep &Pred : SU->Preds) {
    auto It = Pred.getKind() == SDep::Data ? ReadIndex.find(Pred.getSUnit())
                                           : ReadIndex.end();
    if (It != ReadIndex.end())
      NumNeeded = std::max(NumNeeded, It->second + 1);
  }

  if (NumNeeded > NumWaited) {
    unsigned ReadyCycle = LGKMCycles[NumNeeded - 1] + LDSWaitCycles;
    auto *Slot = llvm::find_if(
        WaitSlots, [=](const LDSWaitSlot &S) { return S.Cycle >= ReadyCycle; });
    LDSWaitSlot Wait = {Cycle, LGKMCycles.size(), LastMI, MI};
    bool FoundSlot = Slot != WaitSlots.end();
    if (FoundSlot) {
      Wait = *Slot;
      WaitSlots.erase(Slot);
    } else {
      Top.bumpCycle(++Cycle);
      // The inserted wait may consume the buffer load's only VMEM slot.
      advanceToPlumbBufferSlot(SU);
      Cycle = Top.getCurrCycle();
    }
    while (NumNeeded < Wait.NumIssued &&
           LGKMCycles[NumNeeded] + LDSWaitCycles <= Wait.Cycle)
      ++NumNeeded;
    NumWaited = NumNeeded;
    LDSWaits.push_back({Wait.After, Wait.Before, Wait.NumIssued - NumNeeded});
    LLVM_DEBUG(dbgs() << "PLUMBWAIT " << (FoundSlot ? "slot" : "new") << " @"
                      << Wait.Cycle << " count " << Wait.NumIssued - NumNeeded
                      << " user @" << Cycle << '\n');
  }

  if (SIInstrInfo::usesLGKM_CNT(*MI)) {
    if (isDSRead(*MI))
      ReadIndex[SU] = LGKMCycles.size();
    LGKMCycles.push_back(Cycle);
  }
  LastMI = MI;
}

SUnit *GCNPlumbSchedStrategy::pickNode(bool &IsTopNode) {
  auto CanIssue = [&](SUnit *SU) {
    return !SU->isScheduled && SU->isTopReady() &&
           SU->TopReadyCycle <= Top.getCurrCycle() && !Top.checkHazard(SU);
  };
  auto FindReadyMFMA = [&]() -> SUnit * {
    for (ReadyQueue *Q : {&Top.Available, &Top.Pending})
      for (SUnit *SU : *Q)
        if (SIInstrInfo::isMFMA(*SU->getInstr()) && CanIssue(SU)) {
          DEBUG_WITH_TYPE("plumb-ready-mfma", dbgs()
              << "PLUMBMMA pick bb." << SU->getInstr()->getParent()->getNumber()
              << " cycle=" << Top.getCurrCycle() << " ready="
              << SU->TopReadyCycle << ' ' << *SU << '\n');
          return SU;
        }
    return nullptr;
  };
  function_ref<SUnit *()> PreferTopPick;
  if (PlumbPickReadyMFMA ||
      (PlumbLoopReady &&
       DAG->begin()->getParent()->isSuccessor(DAG->begin()->getParent())))
    PreferTopPick = FindReadyMFMA;

  if (!PlumbLDSSALUFiller || !LDSReadHazard || !RegionPolicy.OnlyTopDown ||
      SchedModel->getIssueWidth() != 1)
    return pickNodeImpl(IsTopNode, nullptr, PreferTopPick);

  auto [Read, ExpectedCycle] = LDSReadHazard->takeDeferredRead();
  if (Read && ExpectedCycle == Top.getCurrCycle() && CanIssue(Read)) {
    if (PreferTopPick)
      if (SUnit *MFMA = PreferTopPick()) {
        IsTopNode = true;
        return takeReadyPick(MFMA);
      }
    DEBUG_WITH_TYPE("plumb-lds-filler", dbgs() << "PLUMBFILL resume c"
                    << Top.getCurrCycle() << ' ' << *Read << '\n');
    IsTopNode = true;
    return takeReadyPick(Read);
  }
  DEBUG_WITH_TYPE("plumb-lds-filler", if (Read) {
    dbgs() << "PLUMBFILL abandon c" << Top.getCurrCycle() << ' ' << *Read
           << '\n';
  });

  return pickNodeImpl(IsTopNode, [&](SUnit *Pick) -> SUnit * {
    const SUnit *Last = LDSReadHazard->getLastIssued();
    if (!Last || !isDSRead(*Last->getInstr()) || !isDSRead(*Pick->getInstr()) ||
        !CanIssue(Pick))
      return Pick;

    CandPolicy NoPolicy;
    SchedCandidate Filler(NoPolicy);
    bool Pending;
    pickNodeFromQueue(Top, NoPolicy, DAG->getTopRPTracker(), Filler, Pending,
                      /*IsBottomUp=*/false, /*ReadyNowOnly=*/true,
                      [&](SUnit *SU) {
                        const MachineInstr &MI = *SU->getInstr();
                        return MI.getOpcode() != AMDGPU::S_ADD_U64_PSEUDO &&
                               isPlumbSALU(MI) && CanIssue(SU) &&
                               SchedModel->getNumMicroOps(&MI) == 1;
                      });
    if (!Filler.isValid() || Filler.RPDelta.Excess.getUnitInc() > 0)
      return Pick;

    unsigned Cycle = Top.getCurrCycle();
    LDSReadHazard->deferRead(Pick, Cycle + 1);
    DEBUG_WITH_TYPE("plumb-lds-filler", dbgs() << "PLUMBFILL insert c"
                    << Cycle << ' ' << *Last << ' ' << *Filler.SU << ' '
                    << *Pick << '\n');
    return Filler.SU;
  }, PreferTopPick);
}

void GCNPlumbSchedStrategy::schedNode(SUnit *SU, bool IsTopNode) {
  if (IsTopNode)
    advanceToPlumbBufferSlot(SU);
  if (PlaceLDSWaits)
    placeLDSWait(SU);
  if (VGPRReliefFloor && IsTopNode && !useGCNTrackers())
    DownwardTracker.advance(*SU->getInstr());
  GCNSchedStrategy::schedNode(SU, IsTopNode);
  const MachineInstr &MI = *SU->getInstr();
  if (getPlumbDSIssueCycles() > 1 && IsTopNode && isDSRead(MI) &&
      MF->getSubtarget<GCNSubtarget>().hasGFX950Insts() &&
      SchedModel->getIssueWidth() == 1 &&
      SchedModel->getNumMicroOps(&MI) == 1) {
    Top.bumpCycle(Top.getCurrCycle() + getPlumbDSIssueCycles() - 1);
    DEBUG_WITH_TYPE("plumb-ds-issue", dbgs()
        << "PLUMBDS bb." << MI.getParent()->getNumber() << ' ' << *SU
        << " issue=" << SU->TopReadyCycle << " next=" << Top.getCurrCycle()
        << '\n');
  }
  if (CoExecHazard) {
    if (CoExecHazard->emittedUnpackedVALU()) {
      ++SU->TopReadyCycle;
      Top.bumpCycle(Top.getCurrCycle() + 1);
    }
    if (unsigned Skip = CoExecHazard->closePlumbBufferShadow(*SU->getInstr())) {
      unsigned Cycle = Top.getCurrCycle();
      LLVM_DEBUG(dbgs() << "PLUMB buffer shadow bump " << Cycle << " -> "
                        << Cycle + Skip << '\n');
      Top.bumpCycle(Cycle + Skip);
    }
  }
  NextFreeCycle = Top.getCurrCycle();
  if (CoExecHazard)
    NextFreeCycle += CoExecHazard->getPlumbTRANSWait();
}

void GCNPlumbSchedStrategy::finalizeSchedule(LiveIntervals &LIS) {
  const auto &ST = MF->getSubtarget<GCNSubtarget>();
  AMDGPU::IsaVersion IV = AMDGPU::getIsaVersion(ST.getCPU());
  DenseMap<MachineInstr *, MachineInstr *> Inserted;
  for (const LDSWait &Wait : LDSWaits) {
    if (Wait.Count >= AMDGPU::getLgkmcntBitMask(IV))
      continue;
    unsigned Imm =
        AMDGPU::encodeLgkmcnt(IV, AMDGPU::getWaitcntBitMask(IV), Wait.Count);
    MachineInstr *&MI = Inserted[Wait.Before];
    if (MI) {
      // Later waits in the same gap cover more reads.
      MI->getOperand(0).setImm(Imm);
      continue;
    }

    MachineBasicBlock &MBB = *Wait.Before->getParent();
    MachineBasicBlock::iterator I = Wait.Before;
    // The region may have been reverted.
    if (!Wait.After || I == MBB.begin() ||
        prev_nodbg(I, MBB.begin()) != Wait.After->getIterator())
      continue;
    MI = BuildMI(MBB, I, DebugLoc(),
                 ST.getInstrInfo()->get(AMDGPU::S_WAITCNT_soft))
             .addImm(Imm);
    LIS.InsertMachineInstrInMaps(*MI);
  }
  LDSWaits.clear();
}

bool GCNPlumbSchedStrategy::tryCandidate(SchedCandidate &Cand,
                                         SchedCandidate &TryCand,
                                         SchedBoundary *Zone) const {
  // Initialize the candidate if needed.
  if (!Cand.isValid()) {
    TryCand.Reason = NodeOrder;
    return true;
  }

  // Avoid spilling by exceeding the register limit.
  if (DAG->isTrackingPressure() &&
      tryPressure(TryCand.RPDelta.Excess, Cand.RPDelta.Excess, TryCand, Cand,
                  RegExcess, TRI, DAG->MF))
    return TryCand.Reason != NoCand;

  // Bias PhysReg Defs and copies to their uses and defined respectively.
  if (tryGreater(biasPhysReg(TryCand.SU, TryCand.AtTop),
                 biasPhysReg(Cand.SU, Cand.AtTop), TryCand, Cand, PhysReg))
    return TryCand.Reason != NoCand;

  bool SameBoundary = Zone != nullptr;
  if (SameBoundary) {
    // Prioritize instructions that read unbuffered resources by stall cycles.
    if (tryLess(Zone->getLatencyStallCycles(TryCand.SU),
                Zone->getLatencyStallCycles(Cand.SU), TryCand, Cand, Stall))
      return TryCand.Reason != NoCand;

    if (PreferVGPRRelief && Zone->isTop() && DAG->isTrackingPressure() &&
        (!VGPRReliefFloor ||
         DownwardTracker.getPressure().getNumRegs(GCNRegPressure::VGPR) >=
             VGPRReliefFloor)) {
      const auto &Tracker = DAG->getTopRPTracker();
      const auto *SRI = static_cast<const SIRegisterInfo *>(TRI);
      auto Relief = [&](SUnit *SU) -> unsigned {
        if (SU->TopReadyCycle > Zone->getCurrCycle())
          return 0;
        unsigned Before, After;
        if (useGCNTrackers()) {
          Before = DownwardTracker.getPressure().getNumRegs(GCNRegPressure::VGPR);
          After = getGCNTrackerPressure(true, SU, SRI)
                      .getNumRegs(GCNRegPressure::VGPR);
        } else {
          constexpr unsigned Set = AMDGPU::RegisterPressureSets::VGPR_32;
          Before = Tracker.getRegSetPressureAtPos()[Set];
          std::vector<unsigned> Pressure, Peak;
          getRegisterPressures(true, Tracker, SU, Pressure, Peak);
          After = Pressure[Set];
        }
        return Before > After ? Before - After : 0;
      };
      const unsigned TryRelief = Relief(TryCand.SU), CandRelief = Relief(Cand.SU);
      if (tryGreater(TryRelief, CandRelief, TryCand, Cand, RegExcess)) {
        DEBUG_WITH_TYPE("plumb-pressure-relief",
                        dbgs() << "VGPR relief: SU(" << TryCand.SU->NodeNum
                               << ") " << TryRelief << " vs SU("
                               << Cand.SU->NodeNum << ") " << CandRelief << '\n');
        return TryCand.Reason != NoCand;
      }
    }

    if (LDSReadHazard && LDSReadHazard->prefersRead() &&
        tryGreater(isDSRead(*TryCand.SU->getInstr()),
                   isDSRead(*Cand.SU->getInstr()), TryCand, Cand,
                   ResourceDemand))
      return TryCand.Reason != NoCand;

    if (CoExecHazard && TryCand.SU->TopReadyCycle <= Zone->getCurrCycle() &&
        Cand.SU->TopReadyCycle <= Zone->getCurrCycle() &&
        tryLess(CoExecHazard->schedulesAsUnpackedVALU(*TryCand.SU->getInstr()),
                CoExecHazard->schedulesAsUnpackedVALU(*Cand.SU->getInstr()),
                TryCand, Cand, ResourceDemand))
      return TryCand.Reason != NoCand;

    // Avoid critical resource consumption and balance the schedule.
    TryCand.initResourceDelta(DAG, SchedModel);
    if (tryLess(TryCand.ResDelta.CritResources, Cand.ResDelta.CritResources,
                TryCand, Cand, ResourceReduce))
      return TryCand.Reason != NoCand;
    if (tryGreater(TryCand.ResDelta.DemandedResources,
                   Cand.ResDelta.DemandedResources, TryCand, Cand,
                   ResourceDemand))
      return TryCand.Reason != NoCand;

    // Unconditionally try to reduce latency.
    if (tryLatency(TryCand, Cand, *Zone))
      return TryCand.Reason != NoCand;

    // Weak edges are for clustering and other constraints.
    if (tryLess(getWeakLeft(TryCand.SU, TryCand.AtTop),
                getWeakLeft(Cand.SU, Cand.AtTop), TryCand, Cand, Weak))
      return TryCand.Reason != NoCand;
  }

  // Keep clustered nodes together to encourage downstream peephole
  // optimizations which may reduce resource requirements.
  //
  // This is a best effort to set things up for a post-RA pass. Optimizations
  // like generating loads of multiple registers should ideally be done within
  // the scheduler pass by combining the loads during DAG postprocessing.
  unsigned CandZoneCluster = Cand.AtTop ? TopClusterID : BotClusterID;
  unsigned TryCandZoneCluster = TryCand.AtTop ? TopClusterID : BotClusterID;
  bool CandIsClusterSucc =
      isTheSameCluster(CandZoneCluster, Cand.SU->ParentClusterIdx);
  bool TryCandIsClusterSucc =
      isTheSameCluster(TryCandZoneCluster, TryCand.SU->ParentClusterIdx);
  if (tryGreater(TryCandIsClusterSucc, CandIsClusterSucc, TryCand, Cand,
                 Cluster))
    return TryCand.Reason != NoCand;

  // Avoid increasing the max critical pressure in the scheduled region.
  if (DAG->isTrackingPressure() &&
      tryPressure(TryCand.RPDelta.CriticalMax, Cand.RPDelta.CriticalMax,
                  TryCand, Cand, RegCritical, TRI, DAG->MF))
    return TryCand.Reason != NoCand;

  // Avoid increasing the max pressure of the entire region.
  if (DAG->isTrackingPressure() &&
      tryPressure(TryCand.RPDelta.CurrentMax, Cand.RPDelta.CurrentMax, TryCand,
                  Cand, RegMax, TRI, DAG->MF))
    return TryCand.Reason != NoCand;

  if (SameBoundary) {
    // Fall through to original instruction order.
    if ((Zone->isTop() && TryCand.SU->NodeNum < Cand.SU->NodeNum) ||
        (!Zone->isTop() && TryCand.SU->NodeNum > Cand.SU->NodeNum)) {
      TryCand.Reason = NodeOrder;
      return true;
    }
  }
  return false;
}

GCNMaxMemoryClauseSchedStrategy::GCNMaxMemoryClauseSchedStrategy(
    const MachineSchedContext *C)
    : GCNSchedStrategy(C) {
  SchedStages.push_back(GCNSchedStageID::MemoryClauseInitialSchedule);
}

/// GCNMaxMemoryClauseSchedStrategy tries best to clause memory instructions as
/// much as possible. This is achieved by:
//  1. Prioritize clustered operations before stall latency heuristic.
//  2. Prioritize long-latency-load before stall latency heuristic.
///
/// \param Cand provides the policy and current best candidate.
/// \param TryCand refers to the next SUnit candidate, otherwise uninitialized.
/// \param Zone describes the scheduled zone that we are extending, or nullptr
///             if Cand is from a different zone than TryCand.
/// \return \c true if TryCand is better than Cand (Reason is NOT NoCand)
bool GCNMaxMemoryClauseSchedStrategy::tryCandidate(SchedCandidate &Cand,
                                                   SchedCandidate &TryCand,
                                                   SchedBoundary *Zone) const {
  // Initialize the candidate if needed.
  if (!Cand.isValid()) {
    TryCand.Reason = NodeOrder;
    return true;
  }

  // Bias PhysReg Defs and copies to their uses and defined respectively.
  if (tryGreater(biasPhysReg(TryCand.SU, TryCand.AtTop),
                 biasPhysReg(Cand.SU, Cand.AtTop), TryCand, Cand, PhysReg))
    return TryCand.Reason != NoCand;

  if (DAG->isTrackingPressure()) {
    // Avoid exceeding the target's limit.
    if (tryPressure(TryCand.RPDelta.Excess, Cand.RPDelta.Excess, TryCand, Cand,
                    RegExcess, TRI, DAG->MF))
      return TryCand.Reason != NoCand;

    // Avoid increasing the max critical pressure in the scheduled region.
    if (tryPressure(TryCand.RPDelta.CriticalMax, Cand.RPDelta.CriticalMax,
                    TryCand, Cand, RegCritical, TRI, DAG->MF))
      return TryCand.Reason != NoCand;
  }

  // MaxMemoryClause-specific: We prioritize clustered instructions as we would
  // get more benefit from clausing these memory instructions.
  unsigned CandZoneCluster = Cand.AtTop ? TopClusterID : BotClusterID;
  unsigned TryCandZoneCluster = TryCand.AtTop ? TopClusterID : BotClusterID;
  bool CandIsClusterSucc =
      isTheSameCluster(CandZoneCluster, Cand.SU->ParentClusterIdx);
  bool TryCandIsClusterSucc =
      isTheSameCluster(TryCandZoneCluster, TryCand.SU->ParentClusterIdx);
  if (tryGreater(TryCandIsClusterSucc, CandIsClusterSucc, TryCand, Cand,
                 Cluster))
    return TryCand.Reason != NoCand;

  // We only compare a subset of features when comparing nodes between
  // Top and Bottom boundary. Some properties are simply incomparable, in many
  // other instances we should only override the other boundary if something
  // is a clear good pick on one boundary. Skip heuristics that are more
  // "tie-breaking" in nature.
  bool SameBoundary = Zone != nullptr;
  if (SameBoundary) {
    // For loops that are acyclic path limited, aggressively schedule for
    // latency. Within an single cycle, whenever CurrMOps > 0, allow normal
    // heuristics to take precedence.
    if (Rem.IsAcyclicLatencyLimited && !Zone->getCurrMOps() &&
        tryLatency(TryCand, Cand, *Zone))
      return TryCand.Reason != NoCand;

    // MaxMemoryClause-specific: Prioritize long latency memory load
    // instructions in top-bottom order to hide more latency. The mayLoad check
    // is used to exclude store-like instructions, which we do not want to
    // scheduler them too early.
    bool TryMayLoad =
        TryCand.SU->isInstr() && TryCand.SU->getInstr()->mayLoad();
    bool CandMayLoad = Cand.SU->isInstr() && Cand.SU->getInstr()->mayLoad();

    if (TryMayLoad || CandMayLoad) {
      bool TryLongLatency =
          TryCand.SU->Latency > 10 * Cand.SU->Latency && TryMayLoad;
      bool CandLongLatency =
          10 * TryCand.SU->Latency < Cand.SU->Latency && CandMayLoad;

      if (tryGreater(Zone->isTop() ? TryLongLatency : CandLongLatency,
                     Zone->isTop() ? CandLongLatency : TryLongLatency, TryCand,
                     Cand, Stall))
        return TryCand.Reason != NoCand;
    }
    // Prioritize instructions that read unbuffered resources by stall cycles.
    if (tryLess(Zone->getLatencyStallCycles(TryCand.SU),
                Zone->getLatencyStallCycles(Cand.SU), TryCand, Cand, Stall))
      return TryCand.Reason != NoCand;
  }

  if (SameBoundary) {
    // Weak edges are for clustering and other constraints.
    if (tryLess(getWeakLeft(TryCand.SU, TryCand.AtTop),
                getWeakLeft(Cand.SU, Cand.AtTop), TryCand, Cand, Weak))
      return TryCand.Reason != NoCand;
  }

  // Avoid increasing the max pressure of the entire region.
  if (DAG->isTrackingPressure() &&
      tryPressure(TryCand.RPDelta.CurrentMax, Cand.RPDelta.CurrentMax, TryCand,
                  Cand, RegMax, TRI, DAG->MF))
    return TryCand.Reason != NoCand;

  if (SameBoundary) {
    // Avoid critical resource consumption and balance the schedule.
    TryCand.initResourceDelta(DAG, SchedModel);
    if (tryLess(TryCand.ResDelta.CritResources, Cand.ResDelta.CritResources,
                TryCand, Cand, ResourceReduce))
      return TryCand.Reason != NoCand;
    if (tryGreater(TryCand.ResDelta.DemandedResources,
                   Cand.ResDelta.DemandedResources, TryCand, Cand,
                   ResourceDemand))
      return TryCand.Reason != NoCand;

    // Avoid serializing long latency dependence chains.
    // For acyclic path limited loops, latency was already checked above.
    if (!RegionPolicy.DisableLatencyHeuristic && TryCand.Policy.ReduceLatency &&
        !Rem.IsAcyclicLatencyLimited && tryLatency(TryCand, Cand, *Zone))
      return TryCand.Reason != NoCand;

    // Fall through to original instruction order.
    if (Zone->isTop() == (TryCand.SU->NodeNum < Cand.SU->NodeNum)) {
      assert(TryCand.SU->NodeNum != Cand.SU->NodeNum);
      TryCand.Reason = NodeOrder;
      return true;
    }
  }

  return false;
}

GCNScheduleDAGMILive::GCNScheduleDAGMILive(
    MachineSchedContext *C, std::unique_ptr<MachineSchedStrategy> S)
    : ScheduleDAGMILive(C, std::move(S)), ST(MF.getSubtarget<GCNSubtarget>()),
      MFI(*MF.getInfo<SIMachineFunctionInfo>()),
      MaxOccupancy(std::min(MFI.getMaxWavesPerEU(),
                            ST.getOccupancyWithWorkGroupSizes(MF).second)),
      StartingOccupancy(MFI.getOccupancy()), MinOccupancy(StartingOccupancy),
      RegionLiveOuts(this, /*IsLiveOut=*/true) {

  // We want regions with a single MI to be scheduled so that we can reason
  // about them correctly during scheduling stages that move MIs between regions
  // (e.g., rematerialization).
  ScheduleSingleMIRegions = true;
  LLVM_DEBUG(dbgs() << "Starting occupancy is " << StartingOccupancy << ".\n");
  if (ST.getCLOpts().schedule_relaxed_occupancy) {
    MinOccupancy = std::min(MFI.getMinAllowedOccupancy(), StartingOccupancy);
    if (MinOccupancy != StartingOccupancy)
      LLVM_DEBUG(dbgs() << "Allowing Occupancy drops to " << MinOccupancy
                        << ".\n");
  }
}

void GCNScheduleDAGMILive::addIGLPMutations(AMDGPU::SchedulingPhase Phase) {
  auto &Strategy = static_cast<GCNSchedStrategy &>(*SchedImpl);
  Strategy.addPreIGLPMutations(*this);
  addMutation(createIGroupLPDAGMutation(Phase));
  Strategy.addPostIGLPMutations(*this);
}

std::unique_ptr<GCNSchedStage>
GCNScheduleDAGMILive::createSchedStage(GCNSchedStageID SchedStageID) {
  switch (SchedStageID) {
  case GCNSchedStageID::OccInitialSchedule:
    return std::make_unique<OccInitialScheduleStage>(SchedStageID, *this);
  case GCNSchedStageID::RewriteMFMAForm:
    return std::make_unique<RewriteMFMAFormStage>(SchedStageID, *this);
  case GCNSchedStageID::UnclusteredHighRPReschedule:
    return std::make_unique<UnclusteredHighRPStage>(SchedStageID, *this);
  case GCNSchedStageID::ClusteredLowOccupancyReschedule:
    return std::make_unique<ClusteredLowOccStage>(SchedStageID, *this);
  case GCNSchedStageID::PreRARematerialize:
    return std::make_unique<PreRARematStage>(SchedStageID, *this);
  case GCNSchedStageID::ILPInitialSchedule:
    return std::make_unique<ILPInitialScheduleStage>(SchedStageID, *this);
  case GCNSchedStageID::MemoryClauseInitialSchedule:
    return std::make_unique<MemoryClauseInitialScheduleStage>(SchedStageID,
                                                              *this);
  case GCNSchedStageID::LiveIntervalRPReschedule:
    return std::make_unique<LiveIntervalRPStage>(SchedStageID, *this);
  }

  llvm_unreachable("Unknown SchedStageID.");
}

void GCNScheduleDAGMILive::schedule() {
  // Collect all scheduling regions. The actual scheduling is performed in
  // GCNScheduleDAGMILive::finalizeSchedule.
  Regions.push_back(std::pair(RegionBegin, RegionEnd));
}

GCNRegPressure GCNScheduleDAGMILive::getRealRegPressure(
    unsigned RegionIdx,
    std::function<void(const GCNRegPressure &)> PressureCallback) const {
  if (Regions[RegionIdx].first == Regions[RegionIdx].second) {
    GCNRegPressure RP = llvm::getRegPressure(MRI, LiveIns[RegionIdx]);
    if (PressureCallback)
      PressureCallback(RP);
    return RP;
  }
  GCNDownwardRPTracker RPTracker(*LIS);
  bool HasInstrs =
      RPTracker.reset(*Regions[RegionIdx].first, Regions[RegionIdx].second,
                      &LiveIns[RegionIdx]);
  // reset() does not pass the live-in pressure to the callback.
  if (PressureCallback) {
    PressureCallback(RPTracker.getPressure());
    RPTracker.setPressureCallback(std::move(PressureCallback));
  }
  if (HasInstrs)
    RPTracker.advance(Regions[RegionIdx].second);
  return RPTracker.moveMaxPressure();
}

static MachineInstr *getLastMIForRegion(MachineBasicBlock::iterator RegionBegin,
                                        MachineBasicBlock::iterator RegionEnd) {
  assert(RegionBegin != RegionEnd && "Region must not be empty");
  return &*skipDebugInstructionsBackward(std::prev(RegionEnd), RegionBegin);
}

void GCNScheduleDAGMILive::computeBlockPressure(unsigned RegionIdx,
                                                const MachineBasicBlock *MBB) {
  GCNDownwardRPTracker RPTracker(*LIS);

  // If the block has the only successor then live-ins of that successor are
  // live-outs of the current block. We can reuse calculated live set if the
  // successor will be sent to scheduling past current block.

  // However, due to the bug in LiveInterval analysis it may happen that two
  // predecessors of the same successor block have different lane bitmasks for
  // a live-out register. Workaround that by sticking to one-to-one relationship
  // i.e. one predecessor with one successor block.
  const MachineBasicBlock *OnlySucc = nullptr;
  if (MBB->succ_size() == 1) {
    auto *Candidate = *MBB->succ_begin();
    if (!Candidate->empty() && Candidate->pred_size() == 1) {
      SlotIndexes *Ind = LIS->getSlotIndexes();
      if (Ind->getMBBStartIdx(MBB) < Ind->getMBBStartIdx(Candidate))
        OnlySucc = Candidate;
    }
  }

  // Scheduler sends regions from the end of the block upwards.
  size_t CurRegion = RegionIdx;
  for (size_t E = Regions.size(); CurRegion != E; ++CurRegion)
    if (Regions[CurRegion].first->getParent() != MBB)
      break;
  --CurRegion;

  auto I = MBB->begin();
  auto LiveInIt = MBBLiveIns.find(MBB);
  auto &Rgn = Regions[CurRegion];
  auto *NonDbgMI = &*skipDebugInstructionsForward(Rgn.first, Rgn.second);
  if (LiveInIt != MBBLiveIns.end()) {
    auto LiveIn = std::move(LiveInIt->second);
    RPTracker.reset(*MBB->begin(), MBB->end(), &LiveIn);
    MBBLiveIns.erase(LiveInIt);
  } else {
    I = Rgn.first;
    auto LRS = BBLiveInMap.lookup(NonDbgMI);
#ifdef EXPENSIVE_CHECKS
    assert(isEqual(getLiveRegsBefore(*NonDbgMI, *LIS), LRS));
#endif
    RPTracker.reset(*I, I->getParent()->end(), &LRS);
  }

  for (;;) {
    I = RPTracker.getNext();

    if (Regions[CurRegion].first == I || NonDbgMI == I) {
      LiveIns[CurRegion] = RPTracker.getLiveRegs();
      RPTracker.clearMaxPressure();
    }

    if (Regions[CurRegion].second == I) {
      Pressure[CurRegion] = RPTracker.moveMaxPressure();
      if (CurRegion-- == RegionIdx)
        break;
      auto &Rgn = Regions[CurRegion];
      NonDbgMI = &*skipDebugInstructionsForward(Rgn.first, Rgn.second);
    }
    RPTracker.advanceBeforeNext();
    RPTracker.advanceToNext();
  }

  if (OnlySucc) {
    if (I != MBB->end()) {
      RPTracker.advanceBeforeNext();
      RPTracker.advanceToNext();
      RPTracker.advance(MBB->end());
    }
    MBBLiveIns[OnlySucc] = RPTracker.moveLiveRegs();
  }
}

DenseMap<MachineInstr *, GCNRPTracker::LiveRegSet>
GCNScheduleDAGMILive::getRegionLiveInMap() const {
  assert(!Regions.empty());
  std::vector<MachineInstr *> RegionFirstMIs;
  RegionFirstMIs.reserve(Regions.size());
  for (auto &[RegionBegin, RegionEnd] : reverse(Regions))
    RegionFirstMIs.push_back(
        &*skipDebugInstructionsForward(RegionBegin, RegionEnd));

  return getLiveRegMap(RegionFirstMIs, /*After=*/false, *LIS);
}

DenseMap<MachineInstr *, GCNRPTracker::LiveRegSet>
GCNScheduleDAGMILive::getRegionLiveOutMap() const {
  assert(!Regions.empty());
  std::vector<MachineInstr *> RegionLastMIs;
  RegionLastMIs.reserve(Regions.size());
  for (auto &[RegionBegin, RegionEnd] : reverse(Regions)) {
    // Skip empty regions.
    if (RegionBegin == RegionEnd)
      continue;
    RegionLastMIs.push_back(getLastMIForRegion(RegionBegin, RegionEnd));
  }
  return getLiveRegMap(RegionLastMIs, /*After=*/true, *LIS);
}

void RegionPressureMap::buildLiveRegMap() {
  IdxToInstruction.clear();

  RegionLiveRegMap =
      IsLiveOut ? DAG->getRegionLiveOutMap() : DAG->getRegionLiveInMap();
  for (unsigned I = 0; I < DAG->Regions.size(); I++) {
    auto &[RegionBegin, RegionEnd] = DAG->Regions[I];
    // Skip empty regions.
    if (RegionBegin == RegionEnd)
      continue;
    MachineInstr *RegionKey =
        IsLiveOut ? getLastMIForRegion(RegionBegin, RegionEnd) : &*RegionBegin;
    IdxToInstruction[I] = RegionKey;
  }
}

void GCNScheduleDAGMILive::finalizeSchedule() {
  // Start actual scheduling here. This function is called by the base
  // MachineScheduler after all regions have been recorded by
  // GCNScheduleDAGMILive::schedule().
  LiveIns.resize(Regions.size());
  Pressure.resize(Regions.size());
  RegionsWithHighRP.resize(static_cast<unsigned>(Regions.size()));
  RegionsWithExcessRP.resize(static_cast<unsigned>(Regions.size()));
  RegionsWithIGLPInstrs.resize(static_cast<unsigned>(Regions.size()));
  RegionsWithHighRP.reset();
  RegionsWithExcessRP.reset();
  RegionsWithIGLPInstrs.reset();

  runSchedStages();
}

void GCNScheduleDAGMILive::runSchedStages() {
  LLVM_DEBUG(dbgs() << "All regions recorded, starting actual scheduling.\n");

  GCNSchedStrategy &S = static_cast<GCNSchedStrategy &>(*SchedImpl);
  if (!Regions.empty()) {
    BBLiveInMap = getRegionLiveInMap();
    if (S.useGCNTrackers())
      RegionLiveOuts.buildLiveRegMap();
  }

#ifndef NDEBUG
  if (ST.getCLOpts().print_max_reg_pressure_regusage_before_scheduler) {
    dumpMaxRegPressure(MF, GCNRegPressure::VGPR, *LIS, MLI);
    dumpMaxRegPressure(MF, GCNRegPressure::SGPR, *LIS, MLI);
    LIS->dump();
  }
#endif

  while (S.advanceStage()) {
    auto Stage = createSchedStage(S.getCurrentStage());
    if (!Stage->initGCNSchedStage())
      continue;

    for (auto Region : Regions) {
      RegionBegin = Region.first;
      RegionEnd = Region.second;
      // Setup for scheduling the region and check whether it should be skipped.
      if (!Stage->initGCNRegion()) {
        Stage->advanceRegion();
        exitRegion();
        continue;
      }

      if (S.useGCNTrackers()) {
        const unsigned RegionIdx = Stage->getRegionIdx();
        S.getDownwardTracker().reset(MRI, LiveIns[RegionIdx]);
        S.getUpwardTracker().reset(
            MRI, RegionLiveOuts.getLiveRegsForRegionIdx(RegionIdx));
      }

      ScheduleDAGMILive::schedule();
      Stage->finalizeGCNRegion();
      Stage->advanceRegion();
      exitRegion();
    }

    Stage->finalizeGCNSchedStage();
  }
  S.finalizeSchedule(*LIS);

#ifndef NDEBUG
  if (ST.getCLOpts().print_max_reg_pressure_regusage_after_scheduler) {
    dumpMaxRegPressure(MF, GCNRegPressure::VGPR, *LIS, MLI);
    dumpMaxRegPressure(MF, GCNRegPressure::SGPR, *LIS, MLI);
    LIS->dump();
  }
#endif
}

#ifndef NDEBUG
raw_ostream &llvm::operator<<(raw_ostream &OS, const GCNSchedStageID &StageID) {
  switch (StageID) {
  case GCNSchedStageID::OccInitialSchedule:
    OS << "Max Occupancy Initial Schedule";
    break;
  case GCNSchedStageID::RewriteMFMAForm:
    OS << "Instruction Rewriting Reschedule";
    break;
  case GCNSchedStageID::UnclusteredHighRPReschedule:
    OS << "Unclustered High Register Pressure Reschedule";
    break;
  case GCNSchedStageID::ClusteredLowOccupancyReschedule:
    OS << "Clustered Low Occupancy Reschedule";
    break;
  case GCNSchedStageID::PreRARematerialize:
    OS << "Pre-RA Rematerialize";
    break;
  case GCNSchedStageID::ILPInitialSchedule:
    OS << "Max ILP Initial Schedule";
    break;
  case GCNSchedStageID::MemoryClauseInitialSchedule:
    OS << "Max memory clause Initial Schedule";
    break;
  case GCNSchedStageID::LiveIntervalRPReschedule:
    OS << "Live Interval RP Reschedule";
    break;
  }

  return OS;
}
#endif

GCNSchedStage::GCNSchedStage(GCNSchedStageID StageID, GCNScheduleDAGMILive &DAG)
    : DAG(DAG), S(static_cast<GCNSchedStrategy &>(*DAG.SchedImpl)), MF(DAG.MF),
      MFI(DAG.MFI), ST(DAG.ST), StageID(StageID) {}

bool GCNSchedStage::initGCNSchedStage() {
  if (!DAG.LIS)
    return false;

  LLVM_DEBUG(dbgs() << "Starting scheduling stage: " << StageID << "\n");
  return true;
}

bool UnclusteredHighRPStage::initGCNSchedStage() {
  if (!ST.getCLOpts().unclustered_high_rp_reschedule)
    return false;

  if (!GCNSchedStage::initGCNSchedStage())
    return false;

  if (DAG.RegionsWithHighRP.none() && DAG.RegionsWithExcessRP.none())
    return false;

  SavedMutations.swap(DAG.Mutations);
  DAG.addMutation(
      createIGroupLPDAGMutation(AMDGPU::SchedulingPhase::PreRAReentry));

  InitialOccupancy = DAG.MinOccupancy;
  // Aggressively try to reduce register pressure in the unclustered high RP
  // stage. Temporarily increase occupancy target in the region.
  TempTargetOccupancy = DAG.getMaxOccupancy() > DAG.MinOccupancy
                            ? InitialOccupancy + 1
                            : InitialOccupancy;
  IsAnyRegionScheduled = false;
  S.SGPRLimitBias = S.HighRPSGPRBias;
  S.VGPRLimitBias = S.HighRPVGPRBias;

  LLVM_DEBUG(
      dbgs()
      << "Retrying function scheduling without clustering. "
         "Aggressively try to reduce register pressure to achieve occupancy "
      << TempTargetOccupancy << ".\n");

  return true;
}

bool ClusteredLowOccStage::initGCNSchedStage() {
  if (!ST.getCLOpts().clustered_low_occupancy_reschedule)
    return false;

  if (!GCNSchedStage::initGCNSchedStage())
    return false;

  // Don't bother trying to improve ILP in lower RP regions if occupancy has not
  // been dropped. All regions will have already been scheduled with the ideal
  // occupancy targets.
  if (DAG.StartingOccupancy <= DAG.MinOccupancy)
    return false;

  LLVM_DEBUG(
      dbgs() << "Retrying function scheduling with lowest recorded occupancy "
             << DAG.MinOccupancy << ".\n");
  return true;
}

bool PreRARematStage::initGCNSchedStage() {
  // FIXME: This pass will invalidate cached BBLiveInMap and MBBLiveIns for
  // regions inbetween the defs and region we sinked the def to. Will need to be
  // fixed if there is another pass after this pass.
  assert(!S.hasNextStage());

  if (!GCNSchedStage::initGCNSchedStage() || DAG.Regions.size() <= 1)
    return false;

  // Set up "spilling targets" for all regions.
  unsigned MaxSGPRs = ST.getMaxNumSGPRs(MF);
  unsigned MaxVGPRs = ST.getMaxNumVGPRs(MF);

  const unsigned VGPRBlockSize = MFI.getDynamicVGPRBlockSize();
  bool HasVectorRegisterExcess = false;
  for (const GCNRegPressure &RP : DAG.Pressure) {
    if (GCNRPTarget(MaxSGPRs, MaxVGPRs, MF, RP).hasVectorRegisterExcess()) {
      HasVectorRegisterExcess = true;
      break;
    }
  }
  if (HasVectorRegisterExcess || DAG.MinOccupancy >= DAG.getMaxOccupancy()) {
    // In addition to register usage being above addressable limits, occupancy
    // below the minimum is considered like "spilling" as well.
    TargetOcc = std::nullopt;
  } else {
    // There is no spilling and room to improve occupancy; set up "increased
    // occupancy targets" for all regions.
    TargetOcc = DAG.MinOccupancy + 1;
    MaxSGPRs = ST.getMaxNumSGPRs(*TargetOcc, false);
    MaxVGPRs = ST.getMaxNumVGPRs(*TargetOcc, VGPRBlockSize);
  }

  LLVM_DEBUG({
    dbgs() << "In function ";
    MF.getFunction().printAsOperand(dbgs(), false);
    dbgs() << ": rematerializing to ";
    if (TargetOcc) {
      dbgs() << "increase occupancy from " << *TargetOcc - 1 << '\n';
    } else {
      dbgs() << "reduce spilling (minimum target occupancy is "
             << MFI.getMinWavesPerEU() << ")\n";
    }
  });

  LiveOuts.reserve(DAG.Regions.size());
  DAG.RegionLiveOuts.buildLiveRegMap();
  for (unsigned RegionIdx : seq(DAG.Regions.size()))
    LiveOuts.push_back(DAG.RegionLiveOuts.getLiveRegsForRegionIdx(RegionIdx));

  Strategy = std::make_unique<GCNRematStrategy>(MF, DAG.Regions, DAG.LiveIns,
                                                LiveOuts, *DAG.LIS, *DAG.MBFI);
  if (TargetOcc.has_value()) {
    // Rematerialization is likely to move instructions into higher frequency
    // regions, increasing their total sum latency. This is acceptable if we are
    // eliminating spills in the process, but when the goal is increasing
    // occupancy we get nothing out of rematerialization if occupancy is not
    // increased in the end; in such cases we want to be able to roll back
    // rematerializations.
    Strategy->startRecordingRemats();
  }

  RescheduleRegions.resize(DAG.Regions.size());
  MutableArrayRef<GCNRegPressure> MaxPressure = DAG.Pressure;
  Strategy->rematerializeFor(MaxSGPRs, MaxVGPRs,
                             /*ReduceSpill=*/!TargetOcc.has_value(),
                             RescheduleRegions, &MaxPressure);
  if (RescheduleRegions.none())
    return false;

  // Reflect changes in the DAG and compute achieved occupancy.
  LLVM_DEBUG(dbgs() << "==== REMAT RESULTS ====\n");
  for (unsigned RegionIdx : RescheduleRegions.set_bits()) {
    DAG.RegionLiveOuts.getLiveRegsForRegionIdx(RegionIdx) = LiveOuts[RegionIdx];
    LLVM_DEBUG(dbgs() << '[' << RegionIdx << "] Achieved occupancy "
                      << DAG.Pressure[RegionIdx].getOccupancy(ST, VGPRBlockSize)
                      << '\n');
  }
  AchievedOcc = computeAchievedOccupancy();

  LLVM_DEBUG({
    dbgs() << "Retrying function scheduling with new min. occupancy of "
           << AchievedOcc << " from rematerializing (original was "
           << DAG.MinOccupancy;
    if (TargetOcc)
      dbgs() << ", target was " << *TargetOcc;
    dbgs() << ")\n";
  });

  DAG.setTargetOccupancy(getStageTargetOccupancy());
  return true;
}

void GCNSchedStage::finalizeGCNSchedStage() {
  DAG.finishBlock();
  LLVM_DEBUG(dbgs() << "Ending scheduling stage: " << StageID << "\n");
}

void UnclusteredHighRPStage::finalizeGCNSchedStage() {
  SavedMutations.swap(DAG.Mutations);
  S.SGPRLimitBias = S.VGPRLimitBias = 0;
  if (DAG.MinOccupancy > InitialOccupancy) {
    assert(IsAnyRegionScheduled);
    LLVM_DEBUG(dbgs() << StageID
                      << " stage successfully increased occupancy to "
                      << DAG.MinOccupancy << '\n');
  } else if (!IsAnyRegionScheduled) {
    assert(DAG.MinOccupancy == InitialOccupancy);
    LLVM_DEBUG(dbgs() << StageID
                      << ": No regions scheduled, min occupancy stays at "
                      << DAG.MinOccupancy << ", MFI occupancy stays at "
                      << MFI.getOccupancy() << ".\n");
  }

  GCNSchedStage::finalizeGCNSchedStage();
}

bool GCNSchedStage::initGCNRegion() {
  // Skip empty scheduling region.
  if (DAG.begin() == DAG.end())
    return false;

  // Check whether this new region is also a new block.
  if (DAG.RegionBegin->getParent() != CurrentMBB)
    setupNewBlock();

  unsigned NumRegionInstrs =
      static_cast<unsigned>(std::distance(DAG.begin(), DAG.end()));
  DAG.enterRegion(CurrentMBB, DAG.begin(), DAG.end(), NumRegionInstrs);

  // Skip regions with 1 schedulable instruction.
  if (DAG.begin() == std::prev(DAG.end()))
    return false;

  LLVM_DEBUG(dbgs() << "********** MI Scheduling **********\n");
  LLVM_DEBUG(dbgs() << MF.getName() << ":" << printMBBReference(*CurrentMBB)
                    << " " << CurrentMBB->getName()
                    << "\n  From: " << *DAG.begin() << "    To: ";
             if (DAG.RegionEnd != CurrentMBB->end()) dbgs() << *DAG.RegionEnd;
             else dbgs() << "End";
             dbgs() << " RegionInstrs: " << NumRegionInstrs << '\n');

  // Save original instruction order before scheduling for possible revert.
  Unsched.clear();
  Unsched.reserve(DAG.NumRegionInstrs);
  if (StageID == GCNSchedStageID::OccInitialSchedule ||
      StageID == GCNSchedStageID::ILPInitialSchedule) {
    const SIInstrInfo *SII = static_cast<const SIInstrInfo *>(DAG.TII);
    for (auto &I : DAG) {
      Unsched.push_back(&I);
      if (SII->isIGLPMutationOnly(I.getOpcode()))
        DAG.RegionsWithIGLPInstrs[RegionIdx] = true;
    }
  } else {
    for (auto &I : DAG)
      Unsched.push_back(&I);
  }

  PressureBefore = DAG.Pressure[RegionIdx];

  LLVM_DEBUG(
      dbgs() << "Pressure before scheduling:\nRegion live-ins:"
             << print(DAG.LiveIns[RegionIdx], DAG.MRI)
             << "Region live-in pressure:  "
             << print(llvm::getRegPressure(DAG.MRI, DAG.LiveIns[RegionIdx]))
             << "Region register pressure: " << print(PressureBefore));

  S.HasHighPressure = false;
  S.KnownExcessRP = isRegionWithExcessRP();

  if (DAG.RegionsWithIGLPInstrs[RegionIdx] &&
      StageID != GCNSchedStageID::UnclusteredHighRPReschedule) {
    SavedMutations.clear();
    SavedMutations.swap(DAG.Mutations);
    bool IsInitialStage = StageID == GCNSchedStageID::OccInitialSchedule ||
                          StageID == GCNSchedStageID::ILPInitialSchedule;
    DAG.addIGLPMutations(IsInitialStage
                             ? AMDGPU::SchedulingPhase::Initial
                             : AMDGPU::SchedulingPhase::PreRAReentry);
  }

  return true;
}

bool UnclusteredHighRPStage::initGCNRegion() {
  // Only reschedule regions that have excess register pressure (i.e. spilling)
  // or had minimum occupancy at the beginning of the stage (as long as
  // rescheduling of previous regions did not make occupancy drop back down to
  // the initial minimum).
  unsigned DynamicVGPRBlockSize = DAG.MFI.getDynamicVGPRBlockSize();
  // If no region has been scheduled yet, the DAG has not yet been updated with
  // the occupancy target. So retrieve it from the temporary.
  unsigned CurrentTargetOccupancy =
      IsAnyRegionScheduled ? DAG.MinOccupancy : TempTargetOccupancy;
  if (!DAG.RegionsWithExcessRP[RegionIdx] &&
      (CurrentTargetOccupancy <= InitialOccupancy ||
       DAG.Pressure[RegionIdx].getOccupancy(ST, DynamicVGPRBlockSize) !=
           InitialOccupancy))
    return false;

  bool IsSchedulingThisRegion = GCNSchedStage::initGCNRegion();
  // If this is the first region scheduled during this stage, make the target
  // occupancy changes in the DAG and MFI.
  if (!IsAnyRegionScheduled && IsSchedulingThisRegion) {
    IsAnyRegionScheduled = true;
    if (DAG.getMaxOccupancy() > DAG.MinOccupancy)
      DAG.setTargetOccupancy(TempTargetOccupancy);
  }
  return IsSchedulingThisRegion;
}

bool ClusteredLowOccStage::initGCNRegion() {
  // We may need to reschedule this region if it wasn't rescheduled in the last
  // stage, or if we found it was testing critical register pressure limits in
  // the unclustered reschedule stage. The later is because we may not have been
  // able to raise the min occupancy in the previous stage so the region may be
  // overly constrained even if it was already rescheduled.
  if (!DAG.RegionsWithHighRP[RegionIdx])
    return false;

  return GCNSchedStage::initGCNRegion();
}

bool PreRARematStage::initGCNRegion() {
  return !RevertAllRegions && RescheduleRegions[RegionIdx] &&
         GCNSchedStage::initGCNRegion();
}

void GCNSchedStage::setupNewBlock() {
  if (CurrentMBB)
    DAG.finishBlock();

  CurrentMBB = DAG.RegionBegin->getParent();
  DAG.startBlock(CurrentMBB);
  // Get real RP for the region if it hasn't be calculated before. After the
  // initial schedule stage real RP will be collected after scheduling.
  if (StageID == GCNSchedStageID::OccInitialSchedule ||
      StageID == GCNSchedStageID::ILPInitialSchedule ||
      StageID == GCNSchedStageID::MemoryClauseInitialSchedule)
    DAG.computeBlockPressure(RegionIdx, CurrentMBB);
}

void GCNSchedStage::finalizeGCNRegion() {
  DAG.Regions[RegionIdx] = std::pair(DAG.RegionBegin, DAG.RegionEnd);
  if (S.HasHighPressure)
    DAG.RegionsWithHighRP[RegionIdx] = true;

  // Revert scheduling if we have dropped occupancy or there is some other
  // reason that the original schedule is better.
  checkScheduling();

  if (DAG.RegionsWithIGLPInstrs[RegionIdx] &&
      StageID != GCNSchedStageID::UnclusteredHighRPReschedule)
    SavedMutations.swap(DAG.Mutations);
}

void PreRARematStage::finalizeGCNRegion() {
  GCNSchedStage::finalizeGCNRegion();
  // When the goal is to increase occupancy, all regions must reach the target
  // occupancy for rematerializations to be possibly useful, otherwise we will
  // just hurt latency for no benefit. If minimum occupancy drops below the
  // target there is no point in trying to re-schedule further regions.
  if (!TargetOcc)
    return;
  RegionReverts.emplace_back(RegionIdx, Unsched, PressureBefore);
  if (DAG.MinOccupancy < *TargetOcc) {
    LLVM_DEBUG(dbgs() << "Region " << RegionIdx
                      << " cannot meet occupancy target, interrupting "
                         "re-scheduling in all regions\n");
    RevertAllRegions = true;
  }
}

void GCNSchedStage::checkScheduling() {
  // The maximum number of arch VGPR on non-unified register file, or the
  // maximum VGPR + AGPR in the unified register file case.
  unsigned MaxVGPRs = ST.getMaxNumVGPRs(MF);
  // The maximum number of arch VGPR for both unified and non-unified register
  // file.
  unsigned MaxArchVGPRs = std::min(MaxVGPRs, ST.getAddressableNumArchVGPRs());

  // The region maximum keeps the VGPR and AVGPR pressure of a single point, so
  // distributing it across the banks can miss a rigid peak at another point.
  // Distribute the pressure of each point instead.
  bool AVGPRBanking = ST.getCLOpts().avgpr_banking;
  unsigned ArchVGPRBankLimit, AGPRBankLimit;
  std::tie(ArchVGPRBankLimit, AGPRBankLimit) = S.getBankLimits();
  unsigned BankedArchVGPRPeak = 0, BankedAGPRPeak = 0, BankedUnifiedPeak = 0;
  std::function<void(const GCNRegPressure &)> TrackBankedPeaks;
  if (AVGPRBanking) {
    TrackBankedPeaks = [&](const GCNRegPressure &RP) {
      auto [ArchNum, AccNum] =
          RP.getBankedVGPRNum(ArchVGPRBankLimit, AGPRBankLimit);
      BankedArchVGPRPeak = std::max(BankedArchVGPRPeak, ArchNum);
      BankedAGPRPeak = std::max(BankedAGPRPeak, AccNum);
      BankedUnifiedPeak =
          std::max(BankedUnifiedPeak,
                   GCNRegPressure::getBankedUnifiedVGPRNum(ArchNum, AccNum));
    };
  }

  // Check the results of scheduling.
  PressureAfter = DAG.getRealRegPressure(RegionIdx, TrackBankedPeaks);

  LLVM_DEBUG(dbgs() << "Pressure after scheduling: " << print(PressureAfter));
  LLVM_DEBUG(dbgs() << "Region: " << RegionIdx << ".\n");

  unsigned DynamicVGPRBlockSize = DAG.MFI.getDynamicVGPRBlockSize();

  bool UnifiedVGPRFile = ST.hasGFX90AInsts();
  unsigned VectorCriticalLimit =
      UnifiedVGPRFile ? S.UnifiedVGPRCriticalLimit : S.VGPRCriticalLimit;
  // Fitting the combined occupancy budget does not rule out spilling in one
  // bank. Keep the per-bank excess checks before taking this early exit.
  if (PressureAfter.getSGPRNum() <= S.SGPRCriticalLimit &&
      PressureAfter.getVGPRNum(UnifiedVGPRFile) <= VectorCriticalLimit &&
      (!UnifiedVGPRFile ||
       (PressureAfter.getArchVGPRNum() <= S.VGPRExcessLimit &&
        PressureAfter.getAGPRNum() <= S.AGPRExcessLimit))) {
    DAG.Pressure[RegionIdx] = PressureAfter;

    // Early out if we have achieved the occupancy target.
    LLVM_DEBUG(dbgs() << "Pressure in desired limits, done.\n");
    return;
  }

  unsigned TargetOccupancy =
      std::min(S.getTargetOccupancy(), DAG.getMaxOccupancy());
  unsigned WavesAfter = std::min(
      TargetOccupancy, PressureAfter.getOccupancy(ST, DynamicVGPRBlockSize));
  unsigned WavesBefore = std::min(
      TargetOccupancy, PressureBefore.getOccupancy(ST, DynamicVGPRBlockSize));
  LLVM_DEBUG(dbgs() << "Occupancy before scheduling: " << WavesBefore
                    << ", after " << WavesAfter << ".\n");

  // We may not be able to keep the current target occupancy because of the just
  // scheduled region. We might still be able to revert scheduling if the
  // occupancy before was higher, or if the current schedule has register
  // pressure higher than the excess limits which could lead to more spilling.
  unsigned NewOccupancy = std::max(WavesAfter, WavesBefore);

  // Allow memory bound functions to drop to 4 waves if not limited by an
  // attribute.
  if (WavesAfter < WavesBefore && WavesAfter < DAG.MinOccupancy &&
      WavesAfter >= MFI.getMinAllowedOccupancy()) {
    LLVM_DEBUG(dbgs() << "Function is memory bound, allow occupancy drop up to "
                      << MFI.getMinAllowedOccupancy() << " waves\n");
    NewOccupancy = WavesAfter;
  }

  if (NewOccupancy < DAG.MinOccupancy) {
    DAG.MinOccupancy = NewOccupancy;
    MFI.limitOccupancy(DAG.MinOccupancy);
    LLVM_DEBUG(dbgs() << "Occupancy lowered for the function to "
                      << DAG.MinOccupancy << ".\n");
  }
  unsigned MaxSGPRs = ST.getMaxNumSGPRs(MF);

  bool BankExcess = AVGPRBanking
                        ? BankedArchVGPRPeak > ArchVGPRBankLimit ||
                              BankedAGPRPeak > AGPRBankLimit
                        : PressureAfter.getArchVGPRNum() > MaxArchVGPRs ||
                              PressureAfter.getAGPRNum() > MaxArchVGPRs;

  unsigned VGPRNum = AVGPRBanking && UnifiedVGPRFile
                         ? BankedUnifiedPeak
                         : PressureAfter.getVGPRNum(UnifiedVGPRFile);
  if (VGPRNum > MaxVGPRs || BankExcess ||
      PressureAfter.getSGPRNum() > MaxSGPRs) {
    DAG.RegionsWithHighRP[RegionIdx] = true;
    DAG.RegionsWithExcessRP[RegionIdx] = true;
  }

  // Revert if this region's schedule would cause a drop in occupancy or
  // spilling.
  if (shouldRevertScheduling(WavesAfter)) {
    modifyRegionSchedule(RegionIdx, Unsched);
    std::tie(DAG.RegionBegin, DAG.RegionEnd) = DAG.Regions[RegionIdx];
  } else {
    DAG.Pressure[RegionIdx] = PressureAfter;
  }
}

unsigned
GCNSchedStage::computeSUnitReadyCycle(const SUnit &SU, unsigned CurrCycle,
                                      DenseMap<unsigned, unsigned> &ReadyCycles,
                                      const TargetSchedModel &SM) {
  unsigned ReadyCycle = CurrCycle;
  for (auto &D : SU.Preds) {
    if (D.isAssignedRegDep()) {
      MachineInstr *DefMI = D.getSUnit()->getInstr();
      unsigned Latency = SM.computeInstrLatency(DefMI);
      unsigned DefReady = ReadyCycles[DAG.getSUnit(DefMI)->NodeNum];
      ReadyCycle = std::max(ReadyCycle, DefReady + Latency);
    }
  }
  ReadyCycles[SU.NodeNum] = ReadyCycle;
  return ReadyCycle;
}

#ifndef NDEBUG
struct EarlierIssuingCycle {
  bool operator()(std::pair<MachineInstr *, unsigned> A,
                  std::pair<MachineInstr *, unsigned> B) const {
    return A.second < B.second;
  }
};

static void printScheduleModel(std::set<std::pair<MachineInstr *, unsigned>,
                                        EarlierIssuingCycle> &ReadyCycles) {
  if (ReadyCycles.empty())
    return;
  unsigned BBNum = ReadyCycles.begin()->first->getParent()->getNumber();
  dbgs() << "\n################## Schedule time ReadyCycles for MBB : " << BBNum
         << " ##################\n# Cycle #\t\t\tInstruction          "
            "             "
            "                            \n";
  unsigned IPrev = 1;
  for (auto &I : ReadyCycles) {
    if (I.second > IPrev + 1)
      dbgs() << "****************************** BUBBLE OF " << I.second - IPrev
             << " CYCLES DETECTED ******************************\n\n";
    dbgs() << "[ " << I.second << " ]  :  " << *I.first << "\n";
    IPrev = I.second;
  }
}
#endif

ScheduleMetrics
GCNSchedStage::getScheduleMetrics(const std::vector<SUnit> &InputSchedule) {
#ifndef NDEBUG
  std::set<std::pair<MachineInstr *, unsigned>, EarlierIssuingCycle>
      ReadyCyclesSorted;
#endif
  const TargetSchedModel &SM = ST.getInstrInfo()->getSchedModel();
  unsigned SumBubbles = 0;
  DenseMap<unsigned, unsigned> ReadyCycles;
  unsigned CurrCycle = 0;
  for (auto &SU : InputSchedule) {
    unsigned ReadyCycle =
        computeSUnitReadyCycle(SU, CurrCycle, ReadyCycles, SM);
    SumBubbles += ReadyCycle - CurrCycle;
#ifndef NDEBUG
    ReadyCyclesSorted.insert(std::make_pair(SU.getInstr(), ReadyCycle));
#endif
    CurrCycle = ++ReadyCycle;
  }
#ifndef NDEBUG
  LLVM_DEBUG(
      printScheduleModel(ReadyCyclesSorted);
      dbgs() << "\n\t"
             << "Metric: "
             << (SumBubbles
                     ? (SumBubbles * ScheduleMetrics::ScaleFactor) / CurrCycle
                     : 1)
             << "\n\n");
#endif

  return ScheduleMetrics(CurrCycle, SumBubbles);
}

ScheduleMetrics
GCNSchedStage::getScheduleMetrics(const GCNScheduleDAGMILive &DAG) {
#ifndef NDEBUG
  std::set<std::pair<MachineInstr *, unsigned>, EarlierIssuingCycle>
      ReadyCyclesSorted;
#endif
  const TargetSchedModel &SM = ST.getInstrInfo()->getSchedModel();
  unsigned SumBubbles = 0;
  DenseMap<unsigned, unsigned> ReadyCycles;
  unsigned CurrCycle = 0;
  for (auto &MI : DAG) {
    SUnit *SU = DAG.getSUnit(&MI);
    if (!SU)
      continue;
    unsigned ReadyCycle =
        computeSUnitReadyCycle(*SU, CurrCycle, ReadyCycles, SM);
    SumBubbles += ReadyCycle - CurrCycle;
#ifndef NDEBUG
    ReadyCyclesSorted.insert(std::make_pair(SU->getInstr(), ReadyCycle));
#endif
    CurrCycle = ++ReadyCycle;
  }
#ifndef NDEBUG
  LLVM_DEBUG(
      printScheduleModel(ReadyCyclesSorted);
      dbgs() << "\n\t"
             << "Metric: "
             << (SumBubbles
                     ? (SumBubbles * ScheduleMetrics::ScaleFactor) / CurrCycle
                     : 1)
             << "\n\n");
#endif

  return ScheduleMetrics(CurrCycle, SumBubbles);
}

bool GCNSchedStage::shouldRevertScheduling(unsigned WavesAfter) {
  if (WavesAfter < DAG.MinOccupancy)
    return true;

  // For dynamic VGPR mode, we don't want to waste any VGPR blocks.
  if (DAG.MFI.isDynamicVGPREnabled()) {
    unsigned BlocksBefore = AMDGPU::IsaInfo::getAllocatedNumVGPRBlocks(
        ST, PressureBefore.getVGPRNum(false),
        DAG.MFI.getDynamicVGPRBlockSize());
    unsigned BlocksAfter = AMDGPU::IsaInfo::getAllocatedNumVGPRBlocks(
        ST, PressureAfter.getVGPRNum(false), DAG.MFI.getDynamicVGPRBlockSize());
    if (BlocksAfter > BlocksBefore)
      return true;
  }

  return false;
}

bool OccInitialScheduleStage::shouldRevertScheduling(unsigned WavesAfter) {
  if (PressureAfter == PressureBefore)
    return false;

  if (GCNSchedStage::shouldRevertScheduling(WavesAfter))
    return true;

  if (shouldRevertInitialSchedule(WavesAfter))
    return true;

  return false;
}

bool UnclusteredHighRPStage::shouldRevertScheduling(unsigned WavesAfter) {
  // If RP is not reduced in the unclustered reschedule stage, revert to the
  // old schedule.
  if ((WavesAfter <=
           PressureBefore.getOccupancy(ST, DAG.MFI.getDynamicVGPRBlockSize()) &&
       mayCauseSpilling(WavesAfter)) ||
      GCNSchedStage::shouldRevertScheduling(WavesAfter)) {
    LLVM_DEBUG(dbgs() << "Unclustered reschedule did not help.\n");
    return true;
  }

  // Do not attempt to relax schedule even more if we are already spilling
  // VGPRs, or if reverting would spill VGPRs. SGPRs spill to VGPR lanes, which
  // is cheap, so if only SGPRs are in excess, still check that the new
  // schedule does not cost too much latency.
  if (isRegionWithExcessRP() &&
      (GCNRPTarget(MF, PressureBefore).hasVectorRegisterExcess() ||
       GCNRPTarget(MF, PressureAfter).hasVectorRegisterExcess()))
    return false;

  LLVM_DEBUG(
      dbgs()
      << "\n\t      *** In shouldRevertScheduling ***\n"
      << "      *********** BEFORE UnclusteredHighRPStage ***********\n");
  ScheduleMetrics MBefore = getScheduleMetrics(DAG.SUnits);
  LLVM_DEBUG(
      dbgs()
      << "\n      *********** AFTER UnclusteredHighRPStage ***********\n");
  ScheduleMetrics MAfter = getScheduleMetrics(DAG);
  unsigned OldMetric = MBefore.getMetric();
  unsigned NewMetric = MAfter.getMetric();
  unsigned ScheduleMetricBias = ST.getCLOpts().schedule_metric_bias;
  unsigned WavesBefore = std::min(
      S.getTargetOccupancy(),
      PressureBefore.getOccupancy(ST, DAG.MFI.getDynamicVGPRBlockSize()));
  unsigned Profit =
      ((WavesAfter * ScheduleMetrics::ScaleFactor) / WavesBefore *
       ((OldMetric + ScheduleMetricBias) * ScheduleMetrics::ScaleFactor) /
       NewMetric) /
      ScheduleMetrics::ScaleFactor;
  LLVM_DEBUG(dbgs() << "\tMetric before " << MBefore << "\tMetric after "
                    << MAfter << "Profit: " << Profit << "\n");
  return Profit < ScheduleMetrics::ScaleFactor;
}

bool ClusteredLowOccStage::shouldRevertScheduling(unsigned WavesAfter) {
  if (PressureAfter == PressureBefore)
    return false;

  if (GCNSchedStage::shouldRevertScheduling(WavesAfter))
    return true;

  if (mayCauseSpilling(WavesAfter))
    return true;

  return false;
}

bool PreRARematStage::shouldRevertScheduling(unsigned WavesAfter) {
  return GCNSchedStage::shouldRevertScheduling(WavesAfter) ||
         mayCauseSpilling(WavesAfter);
}

bool GCNPlumbSchedStrategy::shouldKeepInitialSchedule(
    MachineBasicBlock::iterator Begin, MachineBasicBlock::iterator End) const {
  if (!KeepMHARegion36Schedule)
    return false;
  const auto &MBB = *Begin->getParent();
  if (!MBB.getParent()->getSubtarget<GCNSubtarget>().hasGFX950Insts() ||
      !isMHARegion(MBB, 36) || Begin != MBB.begin() ||
      End != MBB.getFirstTerminator())
    return false;
  LLVM_DEBUG(dbgs() << "Keeping the proposed schedule for gluon_attn_fwd bb.36\n");
  return true;
}

bool ILPInitialScheduleStage::shouldRevertScheduling(unsigned WavesAfter) {
  const auto &[Begin, End] = DAG.Regions[RegionIdx];
  return shouldRevertInitialSchedule(WavesAfter) &&
         !S.shouldKeepInitialSchedule(Begin, End);
}

bool MemoryClauseInitialScheduleStage::shouldRevertScheduling(
    unsigned WavesAfter) {
  return shouldRevertInitialSchedule(WavesAfter);
}

bool LiveIntervalRPStage::initGCNSchedStage() {
  if (!ST.getCLOpts().lirp_reschedule)
    return false;

  if (!GCNSchedStage::initGCNSchedStage())
    return false;

  if (!S.VGPRThresholdPercent) {
    LLVM_DEBUG(dbgs() << "LIRP: expected VGPRThresholdPercent to be enabled, "
                         "not using live interval RP reschedule stage\n");
    return false;
  }

  return true;
}

bool LiveIntervalRPStage::initGCNRegion() {
  const AMDGPUOptions &CLOpts = ST.getCLOpts();
  unsigned InstantRP = DAG.Pressure[RegionIdx].getArchVGPRNum();
  auto [RegionBegin, RegionEnd] = DAG.Regions[RegionIdx];
  if (RegionBegin == RegionEnd)
    return false;

  unsigned LIRP = estimateGreedyVGPRPressure(
      RegionBegin, RegionEnd, DAG.LiveIns[RegionIdx], *DAG.getLIS(),
      DAG.MF.getRegInfo(), static_cast<const SIRegisterInfo &>(*DAG.TRI));

  unsigned NewVGPRThresholdPercent =
      (S.VGPRThresholdPercent * CLOpts.lirp_vgpr_reduction + 99) / 100;

  LLVM_DEBUG(dbgs() << "LIRP: Region " << RegionIdx
                    << ", VGPRThresholdPercent: " << S.VGPRThresholdPercent
                    << " -> " << NewVGPRThresholdPercent
                    << ", VGPRExcessLimit=" << S.VGPRExcessLimit
                    << ", VGPRCriticalLimit=" << S.VGPRCriticalLimit
                    << ", InstantRP=" << InstantRP << ", LIRP=" << LIRP);

  bool DoRescheduling = false;
  // Lower bound on InstantRP to skip over tiny regions.
  unsigned InstantRPLowerBound =
      S.VGPRExcessLimit * CLOpts.lirp_instant_lower_bound / 100;
  if (LIRP > S.VGPRExcessLimit) {
    LLVM_DEBUG(dbgs() << " [LIRP exceeds the limit (" << S.VGPRExcessLimit
                      << "), rescheduling]");
    DoRescheduling = true;
  } else if (LIRP > InstantRP && InstantRP > InstantRPLowerBound) {
    unsigned IncreasePercent = ((LIRP - InstantRP) * 100) / InstantRP;
    if (IncreasePercent > CLOpts.lirp_threshold) {
      LLVM_DEBUG(dbgs() << " [" << IncreasePercent << "% > "
                        << CLOpts.lirp_threshold << "%, rescheduling]");
      DoRescheduling = true;
    }
  }
  LLVM_DEBUG(dbgs() << '\n');

  if (DoRescheduling && GCNSchedStage::initGCNRegion()) {
    SavedVGPRExcessLimit = S.VGPRExcessLimit;
    SavedVGPRCriticalLimit = S.VGPRCriticalLimit;
    SavedUnifiedVGPRCriticalLimit = S.UnifiedVGPRCriticalLimit;
    SavedVGPRThresholdPercent = S.VGPRThresholdPercent;
    S.VGPRThresholdPercent = NewVGPRThresholdPercent;
    return true;
  }

  return false;
}

void LiveIntervalRPStage::finalizeGCNRegion() {
  S.VGPRExcessLimit = SavedVGPRExcessLimit;
  S.VGPRCriticalLimit = SavedVGPRCriticalLimit;
  S.UnifiedVGPRCriticalLimit = SavedUnifiedVGPRCriticalLimit;
  S.VGPRThresholdPercent = SavedVGPRThresholdPercent;
  GCNSchedStage::finalizeGCNRegion();
}

bool GCNSchedStage::mayCauseSpilling(unsigned WavesAfter) {
  // Use the function's retained occupancy as the cap. A region that could
  // support more waves cannot raise the function's occupancy.
  if (WavesAfter <= MFI.getMinWavesPerEU() && isRegionWithExcessRP() &&
      !PressureAfter.less(MF, PressureBefore, DAG.MinOccupancy)) {
    LLVM_DEBUG(dbgs() << "New pressure will result in more spilling.\n");
    return true;
  }

  return false;
}

bool GCNSchedStage::reducesLatency() {
  if (DAG.SUnits.empty())
    return false;

  ScheduleMetrics MBefore = getScheduleMetrics(DAG.SUnits);
  ScheduleMetrics MAfter = getScheduleMetrics(DAG);
  LLVM_DEBUG(dbgs() << "Metric before " << MBefore << "\tMetric after "
                    << MAfter);
  return MAfter.getMetric() < MBefore.getMetric();
}

bool GCNSchedStage::shouldRevertInitialSchedule(unsigned WavesAfter) {
  if (!mayCauseSpilling(WavesAfter))
    return false;
  // Use the same cap in both directions so latency only breaks a pressure tie.
  if (PressureBefore.less(MF, PressureAfter, DAG.MinOccupancy))
    return true;

  if (!reducesLatency()) {
    LLVM_DEBUG(dbgs() << "Equivalent RP, new schedule does not reduce "
                         "latency.\n");
    return true;
  }
  LLVM_DEBUG(dbgs() << "Equivalent RP, keeping schedule with better "
                       "latency.\n");
  return false;
}

void GCNSchedStage::modifyRegionSchedule(unsigned RegionIdx,
                                         ArrayRef<MachineInstr *> MIOrder) {
  assert(static_cast<size_t>(std::distance(DAG.Regions[RegionIdx].first,
                                           DAG.Regions[RegionIdx].second)) ==
             MIOrder.size() &&
         "instruction number mismatch");
  if (MIOrder.empty())
    return;

  LLVM_DEBUG(dbgs() << "Reverting scheduling for region " << RegionIdx << '\n');

  // Reconstruct MI sequence by moving instructions in desired order before
  // the current region's start.
  MachineBasicBlock::iterator RegionEnd = DAG.Regions[RegionIdx].first;
  MachineBasicBlock *MBB = MIOrder.front()->getParent();
  for (MachineInstr *MI : MIOrder) {
    // Either move the next MI in order before the end of the region or move the
    // region end past the MI if it is at the correct position.
    MachineBasicBlock::iterator MII = MI->getIterator();
    if (MII != RegionEnd) {
      // Will subsequent splice move MI up past a non-debug instruction?
      bool NonDebugReordered =
          !MI->isDebugInstr() &&
          skipDebugInstructionsForward(RegionEnd, MII) != MII;
      MBB->splice(RegionEnd, MBB, MI);
      // Only update LiveIntervals information if non-debug instructions are
      // reordered. Otherwise debug instructions could cause code generation to
      // change.
      if (NonDebugReordered)
        DAG.LIS->handleMove(*MI, true);
    } else {
      // MI is already at the expected position. However, earlier splices in
      // this loop may have changed neighboring slot indices, so this MI's
      // slot index can become non-monotonic w.r.t. the physical MBB order.
      // Only re-seat when monotonicity is actually violated to avoid
      // unnecessary LiveInterval changes that could perturb scheduling.
      if (!MI->isDebugInstr()) {
        SlotIndex MIIdx = DAG.LIS->getInstructionIndex(*MI);
        SlotIndex PrevIdx = DAG.LIS->getSlotIndexes()->getIndexBefore(*MI);
        if (PrevIdx >= MIIdx)
          DAG.LIS->handleMove(*MI, true);
      }
      ++RegionEnd;
    }
    if (MI->isDebugInstr()) {
      LLVM_DEBUG(dbgs() << "Scheduling " << *MI);
      continue;
    }

    // Reset read-undef flags and update them later.
    RegisterOperands::restoreLivenessFlags(*MI, *DAG.TRI, DAG.MRI, *DAG.LIS,
                                           DAG.ShouldTrackLaneMasks);
    LLVM_DEBUG(dbgs() << "Scheduling " << *MI);
  }

  // The region end doesn't change throughout scheduling since it itself is
  // outside the region (whether that is a MBB end or a terminator MI).
  assert(RegionEnd == DAG.Regions[RegionIdx].second && "region end mismatch");
  DAG.Regions[RegionIdx].first = MIOrder.front();
}

unsigned PreRARematStage::getStageTargetOccupancy() const {
  return TargetOcc ? *TargetOcc : MFI.getMinWavesPerEU();
}

unsigned PreRARematStage::computeAchievedOccupancy() const {
  unsigned Occ = DAG.getMaxOccupancy();
  for (const GCNRegPressure &RP : DAG.Pressure)
    Occ = std::min(Occ, RP.getOccupancy(ST, MFI.getDynamicVGPRBlockSize()));
  return Occ;
}

void PreRARematStage::finalizeGCNSchedStage() {
  // We consider that reducing spilling is always beneficial so we never
  // rollback rematerializations or revert scheduling in such cases.
  if (!TargetOcc) {
    // Re-scheduling targeted the minimum waves per EU, which is only a floor.
    // Record the occupancy the final schedule has instead.
    DAG.setTargetOccupancy(
        std::max(DAG.MinOccupancy, computeAchievedOccupancy()));
    return;
  }

  // When increasing occupancy, it is possible that re-scheduling is not able to
  // achieve the target occupancy in all regions, in which case re-scheduling in
  // all regions should be reverted.
  if (DAG.MinOccupancy >= *TargetOcc)
    return;

  // Revert re-scheduling in all affected regions.
  for (const auto &[RegionIdx, OrigMIOrder, MaxPressure] : RegionReverts) {
    LLVM_DEBUG(dbgs() << "Reverting re-scheduling in region " << RegionIdx
                      << '\n');
    DAG.Pressure[RegionIdx] = MaxPressure;
    modifyRegionSchedule(RegionIdx, OrigMIOrder);
  }

  // It is possible that re-scheduling lowers occupancy over the one achieved
  // just through rematerializations, in which case we revert re-scheduling in
  // all regions but do not roll back rematerializations.
  if (AchievedOcc >= *TargetOcc) {
    DAG.setTargetOccupancy(AchievedOcc);
    return;
  }

  // Reset the target occupancy to what it was pre-rematerialization.
  DAG.setTargetOccupancy(*TargetOcc - 1);
  Strategy->rollbackRecordedRemats();
  for (unsigned RegionIdx : RescheduleRegions.set_bits()) {
    DAG.RegionLiveOuts.getLiveRegsForRegionIdx(RegionIdx) = LiveOuts[RegionIdx];
    DAG.Pressure[RegionIdx] = DAG.getRealRegPressure(RegionIdx);
  }

#ifdef EXPENSIVE_CHECKS
  // In particular, we want to check for coherent MI/slot order in regions in
  // which reverts and/or rollbacks may have happened.
  MF.verify();
#endif

  GCNSchedStage::finalizeGCNSchedStage();
}

void GCNScheduleDAGMILive::setTargetOccupancy(unsigned TargetOccupancy) {
  // A requested minimum above the cap shouldn't leave the scheduler chasing
  // (or recording) an occupancy the function can't reach.
  MinOccupancy = std::min(TargetOccupancy, getMaxOccupancy());
  if (MFI.getOccupancy() < MinOccupancy)
    MFI.increaseOccupancy(MF, MinOccupancy);
  else
    MFI.limitOccupancy(MinOccupancy);
}

static bool hasIGLPInstrs(ScheduleDAGInstrs *DAG) {
  const SIInstrInfo *SII = static_cast<const SIInstrInfo *>(DAG->TII);
  return any_of(*DAG, [SII](MachineBasicBlock::iterator MI) {
    return SII->isIGLPMutationOnly(MI->getOpcode());
  });
}

void GCNPostSchedStrategy::initialize(ScheduleDAGMI *DAG) {
  PostGenericScheduler::initialize(DAG);
  if (RegionPolicy.OnlyTopDown)
    AMDGPU::addCacheCapacityHazardRecognizer(
        Top.HazardRec, DAG->MF.getSubtarget<GCNSubtarget>());
}

GCNPostScheduleDAGMILive::GCNPostScheduleDAGMILive(
    MachineSchedContext *C, std::unique_ptr<MachineSchedStrategy> S,
    bool RemoveKillFlags)
    : ScheduleDAGMI(C, std::move(S), RemoveKillFlags) {}

void GCNPostScheduleDAGMILive::schedule() {
  HasIGLPInstrs = hasIGLPInstrs(this);
  if (HasIGLPInstrs) {
    SavedMutations.clear();
    SavedMutations.swap(Mutations);
    addMutation(createIGroupLPDAGMutation(AMDGPU::SchedulingPhase::PostRA));
  }

  ScheduleDAGMI::schedule();
}

void GCNPostScheduleDAGMILive::exitRegion() {
  if (HasIGLPInstrs) {
    SavedMutations.swap(Mutations);
    HasIGLPInstrs = false;
  }
  ScheduleDAGMI::exitRegion();
}
