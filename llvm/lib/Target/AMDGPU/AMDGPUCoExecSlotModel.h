//===- AMDGPUCoExecSlotModel.h - Co-execution slot model --------*- C++ -*-===//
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

#ifndef LLVM_LIB_TARGET_AMDGPU_AMDGPUCOEXECSLOTMODEL_H
#define LLVM_LIB_TARGET_AMDGPU_AMDGPUCOEXECSLOTMODEL_H

#include "AMDGPUCoExecInfo.h"
#include "AMDGPUInsertionSchedule.h"

namespace llvm {

class GCNSubtarget;
class MachineRegisterInfo;

namespace AMDGPU {

/// COPY, SUBREG_TO_REG, REG_SEQUENCE, INSERT_SUBREG or EXTRACT_SUBREG.
bool isCopyFamily(const MachineInstr &MI);

class CoExecSlotModel final : public SlotModel {
public:
  CoExecSlotModel(const GCNSubtarget &ST, const MachineRegisterInfo &MRI);

  bool takesSlot(const SUnit &SU) const override;
  bool canPlace(const SUnit &SU, int Cycle,
                const InsertionSchedule &S) const override;
  unsigned maxShadow() const override { return MaxCoExecStages; }

  /// classifyFlavor, but COPY-family ops into a physreg go by that register.
  InstructionFlavor getFlavor(const MachineInstr &MI) const;

private:
  struct State;
  unsigned getStall(const State &St, const MachineInstr &MI) const;
  void emit(State &St, const MachineInstr &MI) const;

  const SIInstrInfo &TII;
  const SIRegisterInfo &TRI;
  const MachineRegisterInfo &MRI;
};

} // namespace AMDGPU
} // namespace llvm

#endif // LLVM_LIB_TARGET_AMDGPU_AMDGPUCOEXECSLOTMODEL_H
