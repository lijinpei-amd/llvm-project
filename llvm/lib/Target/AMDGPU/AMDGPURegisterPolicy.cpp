//===-- AMDGPURegisterPolicy.cpp
//-------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "AMDGPURegisterPolicy.h"
#include "AMDGPU.h"
#include "GCNSubtarget.h"
#include "SIInstrInfo.h"
#include "SIRegisterInfo.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/SHA256.h"
#include "llvm/Support/YAMLTraits.h"

using namespace llvm;

#define DEBUG_TYPE "amdgpu-register-policy"

static cl::opt<std::string> PolicyPath(
    "amdgpu-register-policy", cl::Hidden,
    cl::desc("YAML source-location register policy for MFMA and LDS reads"));
static cl::opt<std::string> PolicyHash(
    "amdgpu-register-policy-sha256", cl::Hidden,
    cl::desc("Expected SHA256 of the register policy (also a cache key)"));

namespace {
struct Rule {
  std::string Function, File, Kind, A, B, CD, Dst;
  unsigned Line = 0, Column = 0;
  std::optional<unsigned> Count;
  std::optional<bool> TieCD;
};
struct Policy {
  unsigned Version = 0;
  std::vector<Rule> Rules;
};
} // namespace

LLVM_YAML_IS_SEQUENCE_VECTOR(Rule)

namespace llvm::yaml {
template <> struct MappingTraits<Rule> {
  static void mapping(IO &IO, Rule &R) {
    IO.mapRequired("function", R.Function);
    IO.mapRequired("file", R.File);
    IO.mapRequired("line", R.Line);
    IO.mapRequired("kind", R.Kind);
    IO.mapOptional("column", R.Column);
    IO.mapOptional("a", R.A);
    IO.mapOptional("b", R.B);
    IO.mapOptional("cd", R.CD);
    IO.mapOptional("dst", R.Dst);
    IO.mapOptional("tie_cd", R.TieCD);
    IO.mapOptional("count", R.Count);
  }
};
template <> struct MappingTraits<Policy> {
  static void mapping(IO &IO, Policy &P) {
    IO.mapRequired("version", P.Version);
    IO.mapRequired("rules", P.Rules);
  }
};
} // namespace llvm::yaml

namespace {
[[noreturn]] void fail(const Twine &Message) {
  report_fatal_error(Twine("AMDGPU register policy: ") + Message, false);
}

Policy readPolicy() {
  auto Buffer = MemoryBuffer::getFile(PolicyPath);
  if (!Buffer)
    fail(Twine("cannot read ") + PolicyPath + ": " +
         Buffer.getError().message());
  if (!PolicyHash.empty()) {
    auto Hash = SHA256::hash(arrayRefFromStringRef((*Buffer)->getBuffer()));
    if (toHex(Hash, true) != PolicyHash)
      fail("SHA256 mismatch; the policy changed after cache-key generation");
  }
  Policy P;
  yaml::Input Input((*Buffer)->getBuffer());
  Input >> P;
  if (Input.error())
    fail("invalid YAML");
  if (P.Version != 1)
    fail("version must be 1");
  for (const Rule &R : P.Rules) {
    if (R.Function.empty() || R.File.empty() || !R.Line)
      fail("function, file and nonzero line are required");
    if (R.Count && !*R.Count)
      fail("count must be positive");
    for (StringRef Bank : {R.A, R.B, R.CD, R.Dst})
      if (!Bank.empty() && Bank != "agpr" && Bank != "vgpr")
        fail(Twine("unknown bank ") + Bank);
    if (R.Kind == "mfma") {
      if (!R.Dst.empty() ||
          (R.A.empty() && R.B.empty() && R.CD.empty() && !R.TieCD))
        fail("mfma requires a, b, cd or tie_cd; dst is for ds-read");
    } else if (R.Kind == "ds-read") {
      if (R.Dst.empty() || !R.A.empty() || !R.B.empty() || !R.CD.empty() ||
          R.TieCD)
        fail("ds-read requires dst and does not accept MFMA operands");
    } else {
      fail(Twine("unknown instruction kind ") + R.Kind);
    }
  }
  return P;
}

class RegisterPolicy {
  MachineFunction &MF;
  MachineRegisterInfo &MRI;
  const SIInstrInfo &TII;
  const SIRegisterInfo &TRI;

  bool matches(const Rule &R, const MachineInstr &MI) const {
    const DebugLoc &DL = MI.getDebugLoc();
    if (!DL || DL.getLine() != R.Line || (R.Column && DL.getCol() != R.Column))
      return false;
    SmallString<256> FullPath;
    if (!sys::path::is_absolute(DL->getFilename()))
      FullPath = DL->getDirectory();
    sys::path::append(FullPath, DL->getFilename());
    StringRef File = FullPath;
    if (!File.ends_with(R.File) ||
        (File.size() > R.File.size() &&
         File[File.size() - R.File.size() - 1] != '/'))
      return false;
    return R.Kind == "mfma" ? TII.isMFMA(MI)
                            : TII.isDS(MI) && MI.mayLoad() && !MI.mayStore();
  }

  const TargetRegisterClass *bankClass(MachineInstr &MI, unsigned Idx,
                                       StringRef Bank) const {
    const TargetRegisterClass *Allowed = TII.getRegClass(MI.getDesc(), Idx);
    if (!Allowed)
      fail("selected operand has no register class");
    const TargetRegisterClass *RC =
        Bank == "agpr"
            ? TRI.getAGPRClassForBitWidth(TRI.getRegSizeInBits(*Allowed))
            : TRI.getEquivalentVGPRClass(Allowed);
    RC = RC ? TRI.getCommonSubClass(Allowed, RC) : nullptr;
    if (!RC || (Bank == "agpr" && MRI.isReserved(AMDGPU::AGPR0)))
      fail(Twine("illegal ") + Bank + " operand on " +
           TII.getName(MI.getOpcode()));
    return RC;
  }

  void constrain(MachineInstr &MI, unsigned Idx, StringRef Bank,
                 bool ForceCopy = false) {
    MachineOperand &MO = MI.getOperand(Idx);
    if (MO.isImm()) {
      if (Idx != unsigned(AMDGPU::getNamedOperandIdx(MI.getOpcode(),
                                                     AMDGPU::OpName::src2)))
        fail("bank selection requires a register operand");
      return;
    }
    if (!MO.isReg() || !MO.getReg().isVirtual())
      fail("bank selection requires a virtual register operand");
    if (MO.isDef() && MO.getSubReg())
      fail("partial register definitions are not supported");
    const TargetRegisterClass *RC = bankClass(MI, Idx, Bank);
    Register Old = MO.getReg();
    if (!ForceCopy && !MO.getSubReg() &&
        TRI.getCommonSubClass(MRI.getRegClass(Old), RC) == MRI.getRegClass(Old))
      return;
    Register New = MRI.createVirtualRegister(RC);
    if (MO.isDef()) {
      BuildMI(*MI.getParent(), std::next(MI.getIterator()), MI.getDebugLoc(),
              TII.get(TargetOpcode::COPY), Old)
          .addReg(New)
          ->getOperand(0)
          .setIsDead(MO.isDead());
      MO.setIsDead(false);
    } else {
      BuildMI(*MI.getParent(), MI, MI.getDebugLoc(),
              TII.get(TargetOpcode::COPY), New)
          .addReg(Old, MO.isUndef() ? RegState::Undef : RegState::NoFlags,
                  MO.getSubReg());
      MRI.clearKillFlags(Old);
    }
    MO.setReg(New);
    MO.setSubReg(0);
  }

  void apply(MachineInstr &MI, const Rule &R) {
    if (R.Kind == "ds-read") {
      int Idx =
          AMDGPU::getNamedOperandIdx(MI.getOpcode(), AMDGPU::OpName::vdst);
      if (Idx < 0)
        fail("LDS read has no vdst operand");
      constrain(MI, Idx, R.Dst);
      return;
    }
    unsigned D =
        AMDGPU::getNamedOperandIdx(MI.getOpcode(), AMDGPU::OpName::vdst);
    unsigned C =
        AMDGPU::getNamedOperandIdx(MI.getOpcode(), AMDGPU::OpName::src2);
    bool Tied = MI.getOperand(C).isReg() && MI.getOperand(C).isTied();
    if (Tied)
      MI.untieRegOperand(C);
    unsigned Opcode = MI.getOpcode();
    if (!R.CD.empty()) {
      bool IsAGPR = TRI.hasAGPRs(TII.getRegClass(MI.getDesc(), D));
      if (IsAGPR != (R.CD == "agpr")) {
        int NewOpcode = -1;
        if (!IsAGPR)
          NewOpcode = AMDGPU::getAGPRFormOp(Opcode);
        else
          for (unsigned I = 0; I < TII.getNumOpcodes(); ++I)
            if (AMDGPU::getAGPRFormOp(I) == int(Opcode)) {
              NewOpcode = I;
              break;
            }
        if (NewOpcode < 0)
          fail("requested MFMA C/D form does not exist");
        Opcode = NewOpcode;
      }
    }
    Tied = R.TieCD.value_or(Tied) && MI.getOperand(C).isReg();
    int Mac = AMDGPU::getMFMAMacOp(Opcode);
    int Untied = AMDGPU::getMFMAEarlyClobberOp(Opcode);
    if (Tied && Mac >= 0)
      Opcode = Mac;
    else if (!Tied && Untied >= 0)
      Opcode = Untied;
    if (TII.pseudoToMCOpcode(Opcode) < 0)
      fail(Twine("MFMA form has no encoding on this GPU: ") +
           TII.getName(Opcode));
    MI.setDesc(TII.get(Opcode));
    MI.getOperand(D).setIsEarlyClobber(
        MI.getDesc().getOperandConstraint(D, MCOI::EARLY_CLOBBER) != -1);
    if (!R.A.empty())
      constrain(MI, AMDGPU::getNamedOperandIdx(Opcode, AMDGPU::OpName::src0),
                R.A);
    if (!R.B.empty())
      constrain(MI, AMDGPU::getNamedOperandIdx(Opcode, AMDGPU::OpName::src1),
                R.B);
    std::string CD = R.CD;
    if (Tied && CD.empty())
      CD = TRI.hasAGPRs(TII.getRegClass(MI.getDesc(), D)) ? "agpr" : "vgpr";
    if (!CD.empty()) {
      constrain(MI, D, CD);
      constrain(MI, C, CD, Tied);
    }
    if (Tied) {
      if (MI.getDesc().getOperandConstraint(C, MCOI::TIED_TO) != int(D))
        fail("requested MFMA has no tied C/D form");
      MI.tieOperands(D, C);
    }
  }

public:
  RegisterPolicy(MachineFunction &MF)
      : MF(MF), MRI(MF.getRegInfo()),
        TII(*MF.getSubtarget<GCNSubtarget>().getInstrInfo()),
        TRI(*MF.getSubtarget<GCNSubtarget>().getRegisterInfo()) {}

  bool run() {
    if (PolicyPath.empty())
      return false;
    Policy P = readPolicy();
    SmallVector<const Rule *> Rules;
    for (const Rule &R : P.Rules) {
      if (none_of(*MF.getFunction().getParent(), [&](const Function &F) {
            return F.getName().starts_with(R.Function);
          }))
        fail(Twine("no function matches prefix ") + R.Function);
      if (MF.getName().starts_with(R.Function))
        Rules.push_back(&R);
    }
    if (Rules.empty())
      return false;
    SmallVector<unsigned> Counts(Rules.size(), 0);
    SmallVector<std::pair<MachineInstr *, unsigned>> Selected;
    for (MachineBasicBlock &MBB : MF)
      for (MachineInstr &MI : MBB) {
        std::optional<unsigned> SelectedRule;
        for (unsigned I = 0; I < Rules.size(); ++I) {
          if (!matches(*Rules[I], MI))
            continue;
          if (SelectedRule)
            fail(Twine("overlapping rules at line ") + Twine(Rules[I]->Line));
          SelectedRule = I;
          ++Counts[I];
        }
        if (SelectedRule)
          Selected.emplace_back(&MI, *SelectedRule);
      }
    for (unsigned I = 0; I < Rules.size(); ++I)
      if (!Counts[I] || (Rules[I]->Count && Counts[I] != *Rules[I]->Count))
        fail(Twine(MF.getName()) + ": line " + Twine(Rules[I]->Line) +
             " matched " + Twine(Counts[I]) + " instructions, expected " +
             (Rules[I]->Count ? Twine(*Rules[I]->Count) : Twine("at least 1")));
    if (Selected.empty())
      return false;
    MF.getFunction().addFnAttr("amdgpu-preserve-vector-reg-banks", "true");
    for (auto [MI, I] : Selected)
      apply(*MI, *Rules[I]);
    return true;
  }
};

class AMDGPURegisterPolicyLegacy : public MachineFunctionPass {
public:
  static char ID;
  AMDGPURegisterPolicyLegacy() : MachineFunctionPass(ID) {}
  StringRef getPassName() const override { return "AMDGPU Register Policy"; }
  bool runOnMachineFunction(MachineFunction &MF) override {
    return RegisterPolicy(MF).run();
  }
  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.setPreservesCFG();
    MachineFunctionPass::getAnalysisUsage(AU);
  }
};
} // namespace

INITIALIZE_PASS(AMDGPURegisterPolicyLegacy, DEBUG_TYPE,
                "AMDGPU Register Policy", false, false)
char AMDGPURegisterPolicyLegacy::ID = 0;
char &llvm::AMDGPURegisterPolicyLegacyID = AMDGPURegisterPolicyLegacy::ID;

PreservedAnalyses
AMDGPURegisterPolicyPass::run(MachineFunction &MF,
                              MachineFunctionAnalysisManager &MFAM) {
  return RegisterPolicy(MF).run() ? PreservedAnalyses::none()
                                  : PreservedAnalyses::all();
}
