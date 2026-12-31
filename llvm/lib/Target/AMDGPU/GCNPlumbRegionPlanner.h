//===- GCNPlumbRegionPlanner.h - Cross-region plan for Plumb ----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIB_TARGET_AMDGPU_GCNPLUMBREGIONPLANNER_H
#define LLVM_LIB_TARGET_AMDGPU_GCNPLUMBREGIONPLANNER_H

#include "llvm/CodeGen/MachineInstr.h"

namespace llvm {

class SIInstrInfo;

namespace PlumbModel {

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

unsigned getVALUIssueClocks(const MachineInstr &MI, const SIInstrInfo &TII);

} // namespace PlumbModel

} // namespace llvm

#endif // LLVM_LIB_TARGET_AMDGPU_GCNPLUMBREGIONPLANNER_H
