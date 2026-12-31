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
#include "llvm/Support/AMDGPUAsyncStages.h"

using namespace llvm;
using namespace llvm::PlumbModel;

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

unsigned PlumbModel::getVALUIssueClocks(const MachineInstr &MI,
                                        const SIInstrInfo &TII) {
  StringRef Opcode = TII.getName(MI.getOpcode());
  if (Opcode.starts_with("V_EXP_") || Opcode.starts_with("V_LOG_") ||
      Opcode.starts_with("V_RCP_") || Opcode.starts_with("V_RSQ_") ||
      Opcode.starts_with("V_SQRT_") || Opcode.contains("PERMLANE") ||
      Opcode.starts_with("V_MUL_LO_U32") || Opcode.starts_with("V_MAD_U64"))
    return 8;
  return ClocksPerSchedCycle;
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
