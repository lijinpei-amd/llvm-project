//===- GCNPlumbRegionPlanner.h - Cross-region plan for Plumb ----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIB_TARGET_AMDGPU_GCNPLUMBREGIONPLANNER_H
#define LLVM_LIB_TARGET_AMDGPU_GCNPLUMBREGIONPLANNER_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/CodeGen/MachineBasicBlock.h"
#include <optional>

namespace llvm {

class DominatorTree;
class Function;
class GCNSubtarget;
class LiveIntervals;
class MachineFunction;
class MachineLoopInfo;
class SIInstrInfo;

namespace PlumbModel {

bool usesPlumbScheduler(const Function &F, const GCNSubtarget &ST);
bool useRegionPlan();
bool inferLDSAliasScopes(Function &F, const GCNSubtarget &ST,
                         const DominatorTree *DT);

constexpr unsigned ClocksPerSchedCycle = 4;
/// Clocks from the end of LDS service to the data return.
constexpr unsigned LDSReturnLatency = 35;
/// LDS reads of one wave that can wait for service (one wave per SIMD).
constexpr unsigned LDSFIFOSize = 4;

bool isCopyStage(const MachineInstr &MI, unsigned Opcode);
bool isAsyncCopy(const MachineInstr &MI, const SIInstrInfo &TII);
bool isDSRead(const MachineInstr &MI);

unsigned getLDSReadServiceClocks(const MachineInstr &MI,
                                 const SIInstrInfo &TII);

unsigned getTRANSIssueCycles(const MachineInstr &MI);

unsigned getVALUIssueClocks(const MachineInstr &MI, const SIInstrInfo &TII);

unsigned getLoadedLDSReadLatency(const MachineInstr &MI,
                                 const SIInstrInfo &TII);

} // namespace PlumbModel

class GCNPlumbRegionPlanner {
public:
  using Region =
      std::pair<MachineBasicBlock::iterator, MachineBasicBlock::iterator>;

  void plan(const MachineFunction &MF, const MachineLoopInfo *MLI,
            ArrayRef<Region> Regions, bool ModelReadExits, LiveIntervals &LIS);

  /// Keep the drain through retries and remove it only after final rejection.
  void rejectRegion(Region R);
  void finalize(LiveIntervals &LIS);

  /// The region feeds MFMAs from both buffer loads and staged LDS reads.
  bool hasMixedMFMAInputs(Region R) const {
    return !DirectLoads.empty() &&
           llvm::any_of(make_range(R.first, R.second),
                        [&](const MachineInstr &MI) {
                          return DirectLoads.contains(&MI);
                        });
  }

  /// Scheduler cycles from region end to the first covering wait.
  std::optional<unsigned> getCopyDeadline(const MachineInstr &MI) const {
    auto It = CopyDeadline.find(&MI);
    return It == CopyDeadline.end() ? std::nullopt : std::optional(It->second);
  }

  unsigned getReadExitLatency(const MachineInstr &MI) const {
    return ReadExitLatency.lookup(&MI);
  }

  unsigned getReadSpacing(const MachineInstr &MI) const {
    return ReadSpacing.lookup(&MI);
  }

private:
  // The terminating branch stays outside the scheduled region.
  struct Drain {
    MachineInstr *Wait;
    bool Rejected = false;
  };
  DenseMap<const MachineInstr *, Drain> Drains;
  DenseSet<const MachineInstr *> DirectLoads;
  DenseMap<const MachineInstr *, unsigned> CopyDeadline;
  DenseMap<const MachineInstr *, unsigned> ReadExitLatency;
  DenseMap<const MachineInstr *, unsigned> ReadSpacing;
};

} // namespace llvm

#endif // LLVM_LIB_TARGET_AMDGPU_GCNPLUMBREGIONPLANNER_H
