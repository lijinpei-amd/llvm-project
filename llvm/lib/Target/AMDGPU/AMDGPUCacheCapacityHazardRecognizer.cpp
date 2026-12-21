//===-- AMDGPUCacheCapacityHazardRecognizer.cpp ----------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file implements a hazard recognizer for modeling L1 data cache capacity
// pressure during instruction scheduling on AMDGPU processors.
//
//===----------------------------------------------------------------------===//

#include "AMDGPUCacheCapacityHazardRecognizer.h"
#include "AMDGPUWaitcntUtils.h"
#include "GCNSubtarget.h"
#include "SIInstrInfo.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Debug.h"

#include <algorithm>
#include <numeric>
#include <optional>

#define DEBUG_TYPE "amdgpu-l1-hazard"

namespace llvm {
namespace AMDGPU {

static cl::opt<bool>
    L1Hazard("amdgpu-l1-hazard", cl::init(false),
             cl::desc("Enable hazard recognizer for L1 data cache."));

static cl::opt<unsigned>
    L1Bytes("amdgpu-l1-bytes", cl::init(32),
            cl::desc("Per thread effective byte size of L1 data cache."));

namespace {

struct L1SpeedParser : public cl::parser<std::pair<unsigned, unsigned>> {
  L1SpeedParser(cl::Option &O) : cl::parser<std::pair<unsigned, unsigned>>(O) {}

  bool parse(cl::Option &O, StringRef ArgName, StringRef Arg,
             std::pair<unsigned, unsigned> &Val) {
    auto [NumStr, DenStr] = Arg.split('/');
    unsigned Num;
    if (NumStr.getAsInteger(0, Num))
      return O.error("'" + Arg + "' invalid for L1 speed (expected N or N/D)");
    if (DenStr.empty()) {
      Val = {Num, 1};
      return false;
    }
    unsigned Den;
    if (DenStr.getAsInteger(0, Den) || Den == 0)
      return O.error("'" + Arg +
                     "' invalid for L1 speed (expected N or N/D with D > 0)");
    Val = {Num, Den};
    return false;
  }
};

} // namespace

static cl::opt<std::pair<unsigned, unsigned>, false, L1SpeedParser>
    L1Speed("amdgpu-l1-speed", cl::init(std::pair<unsigned, unsigned>{1, 1}),
            cl::desc("Per thread effective bytes per cycle of L1 data cache "
                     "(integer N or fraction N/D)."));

static cl::opt<unsigned>
    L1Latency("amdgpu-l1-latency", cl::init(0),
              cl::desc("Minimum cycles before an instruction's L1 data cache "
                       "space can be freed."));

static cl::opt<unsigned>
    L1MinBytes("amdgpu-l1-min-bytes", cl::init(0),
               cl::desc("Minimum per-thread effective bytes charged per L1 "
                        "memory operation."));

static cl::opt<unsigned>
    L1LDSDMAMinBytes("amdgpu-l1-lds-dma-min-bytes", cl::init(12),
                     cl::desc("Minimum per-thread effective bytes charged per "
                              "LDS-DMA load."));

static cl::opt<unsigned> L1BufferLoadBurstSize(
    "amdgpu-l1-buffer-load-burst-size", cl::Hidden, cl::init(0),
    cl::desc("Number of buffer loads per burst in a CoExec loop header"));

static cl::opt<unsigned> L1LoopEntryDelay(
    "amdgpu-l1-loop-entry-delay", cl::Hidden, cl::init(0),
    cl::desc("Earliest cycle of the first paced buffer load in a loop header"));

static cl::opt<unsigned> L1BufferLoadIssueGap(
    "amdgpu-l1-buffer-load-issue-gap", cl::Hidden, cl::init(0),
    cl::desc("Minimum cycles between buffer loads within a burst"));

static cl::opt<unsigned> L1BufferLoadBurstGap(
    "amdgpu-l1-buffer-load-burst-gap", cl::Hidden, cl::init(0),
    cl::desc("Minimum cycles from the last buffer load of one burst to the "
             "first buffer load of the next burst"));

static cl::opt<bool> L1FillOnFirstLoad(
    "amdgpu-l1-fill-on-first-load", cl::init(false),
    cl::desc("After the first L1-consuming load in a region issues, assume "
             "remaining L1 capacity is 0 so subsequent loads wait "
             "needed-space/speed."));

std::unique_ptr<CacheCapacityHazardRecognizer>
createCacheCapacityHazardRecognizer(const GCNSubtarget &ST) {
  if (!L1Hazard)
    return nullptr;
  return std::make_unique<CacheCapacityHazardRecognizer>(
      L1Bytes,
      BytesPerCycle{L1Speed.getValue().first, L1Speed.getValue().second},
      L1Latency, getIsaVersion(ST.getCPU()), L1MinBytes, L1LDSDMAMinBytes,
      L1FillOnFirstLoad);
}

/// Cap on the user-controlled L1 latency. The internal IssueHistory ring
/// buffer is sized in cycles, so an unclamped cl::opt could request a
/// pathologically large allocation per scheduling region.
static constexpr unsigned MaxLatencyClamp = 10000;

namespace {
unsigned getFallbackVMEMBytes(const MachineInstr &MI) {
  if (!MI.mayLoad() && !MI.mayStore())
    return 0;
  unsigned Opc = MI.getOpcode();
  if (SIInstrInfo::isMUBUF(MI) && !AMDGPU::getMUBUFIsBufferInv(Opc)) {
    int Elts = AMDGPU::getMUBUFElements(Opc);
    return Elts > 0 ? static_cast<unsigned>(Elts) * 4 : 4;
  }
  if (SIInstrInfo::isMTBUF(MI)) {
    int Elts = AMDGPU::getMTBUFElements(Opc);
    return Elts > 0 ? static_cast<unsigned>(Elts) * 4 : 4;
  }
  if ((SIInstrInfo::isFLAT(MI) && !SIInstrInfo::isFLATScratch(MI)) ||
      SIInstrInfo::mayWriteLDSThroughDMA(MI))
    return 4;
  return 0;
}

std::optional<unsigned> getInstrVMCNT(MachineInstr *MI, AMDGPU::IsaVersion IV) {
  unsigned Opcode = SIInstrInfo::getNonSoftWaitcntOpcode(MI->getOpcode());
  if (Opcode == AMDGPU::S_WAITCNT) {
    unsigned IEnc = MI->getOperand(0).getImm();
    AMDGPU::Waitcnt Waitcnt = AMDGPU::decodeWaitcnt(IV, IEnc);
    return Waitcnt.get(InstCounterType::LOAD_CNT);
  }
  return std::nullopt;
}
} // namespace

unsigned CacheCapacityHazardRecognizer::getEffectiveCacheBytes(
    const MachineInstr *MI) const {
  unsigned Res = 0;
  for (auto *MMO : MI->memoperands()) {
    auto AS = MMO->getAddrSpace();
    if (AS == AMDGPUAS::FLAT_ADDRESS || AS == AMDGPUAS::GLOBAL_ADDRESS ||
        AS == AMDGPUAS::BUFFER_RESOURCE) {
      auto MMOSize = MMO->getSize();
      if (MMOSize.hasValue() && MMOSize.isPrecise() && !MMOSize.isScalable())
        Res += (unsigned)MMOSize.getValue().getFixedValue();
    }
  }
  if (Res == 0)
    Res = getFallbackVMEMBytes(*MI);
  if (Res > 0) {
    if (SIInstrInfo::mayWriteLDSThroughDMA(*MI))
      Res = std::max(Res, LdsDmaMinBytes);
    Res = std::max(Res, MinBytes);
  }
  return Res;
}

CacheCapacityHazardRecognizer::CacheCapacityHazardRecognizer(
    unsigned CapacityBytes, BytesPerCycle DrainRate, unsigned LatencyIn,
    AMDGPU::IsaVersion IsaVer, unsigned MinBytes, unsigned LdsDmaMinBytes,
    bool FillOnFirstLoad)
    : IsaVer(IsaVer), Latency(std::min(LatencyIn, MaxLatencyClamp)),
      MinBytes(MinBytes), LdsDmaMinBytes(LdsDmaMinBytes),
      FillOnFirstLoad(FillOnFirstLoad) {
  if (LatencyIn > MaxLatencyClamp)
    LLVM_DEBUG(dbgs() << "L1Hazard: clamping latency from " << LatencyIn
                      << " to " << MaxLatencyClamp << "\n");
  assert(DrainRate.Dividend > 0 && DrainRate.Divisor > 0 &&
         "BytesPerCycle dividend and divisor must be positive");
  unsigned GCD = std::gcd(DrainRate.Dividend, DrainRate.Divisor);
  ScaledDrainPerCycle = DrainRate.Dividend / GCD;
  BytesScaleFactor = DrainRate.Divisor / GCD;
  ScaledCapacityBytes = CapacityBytes * BytesScaleFactor;
  unsigned MaxCycles =
      Latency +
      (ScaledCapacityBytes + ScaledDrainPerCycle - 1) / ScaledDrainPerCycle;
  // Buffer must accommodate both the time horizon (MaxCycles) and the worst-
  // case slot count: with multi-issue and small per-load footprints, up to
  // ScaledCapacityBytes entries can pile up before the byte cap blocks further
  // issues. Sizing only by MaxCycles undercounts when ScaledDrainPerCycle > 1.
  IssueHistory.resize(std::max(MaxCycles, ScaledCapacityBytes) + 1);
  MaxLookAhead = MaxCycles;
}

void CacheCapacityHazardRecognizer::Reset() {
  ScaledUsedBytes = 0;
  HasIssuedLoad = false;
  CurrentCycle = 0;
  IssueHead = IssueTail = 0;
  BufferLoadsInBurst = 0;
  NextBufferLoadCycle = PaceBufferLoads ? L1LoopEntryDelay.getValue() : 0;
}

void CacheCapacityHazardRecognizer::enableBufferLoadPacing() {
  PaceBufferLoads = L1BufferLoadBurstSize != 0;
  if (PaceBufferLoads) {
    NextBufferLoadCycle = L1LoopEntryDelay;
    MaxLookAhead = std::max(
        {MaxLookAhead, L1LoopEntryDelay.getValue(),
         L1BufferLoadIssueGap.getValue(), L1BufferLoadBurstGap.getValue()});
  }
}

bool CacheCapacityHazardRecognizer::isPacedBufferLoad(
    const MachineInstr &MI) const {
  return PaceBufferLoads && SIInstrInfo::isBUF(MI) && MI.mayLoad() &&
         (!MI.mayStore() || SIInstrInfo::mayWriteLDSThroughDMA(MI));
}

unsigned CacheCapacityHazardRecognizer::getBufferLoadWaitStates(
    const MachineInstr &MI) const {
  if (CurrentCycle >= NextBufferLoadCycle || !isPacedBufferLoad(MI))
    return 0;
  return NextBufferLoadCycle - CurrentCycle;
}

void CacheCapacityHazardRecognizer::waitLessThanInstr(unsigned InstrCount) {
  while (historySize() > InstrCount) {
    AdvanceCycle();
  }
}

void CacheCapacityHazardRecognizer::issueBytes(unsigned Bytes, bool FillCache) {
  if (Bytes == 0) {
    return;
  }
  unsigned ScaledBytes = Bytes * BytesScaleFactor;
  // Clamp to ScaledCapacityBytes so an instruction whose footprint exceeds the
  // modeled cache cannot make the drain loop below spin forever. Real-world
  // load groups larger than capacity will still drain the FIFO between issues.
  if (ScaledBytes > ScaledCapacityBytes) {
    LLVM_DEBUG(dbgs() << "L1Hazard: clamping issue footprint from " << Bytes
                      << " to capacity ("
                      << ScaledCapacityBytes / BytesScaleFactor
                      << ") bytes\n");
    ScaledBytes = ScaledCapacityBytes;
  }
  while (ScaledUsedBytes + ScaledBytes > ScaledCapacityBytes) {
    AdvanceCycle();
  }
  unsigned ReservedBytes =
      FillCache ? ScaledCapacityBytes - ScaledUsedBytes : ScaledBytes;
  ScaledUsedBytes += ReservedBytes;
  IssueHistory[IssueHead] = {ReservedBytes, CurrentCycle};
  IssueHead += 1;
  if (IssueHead == IssueHistory.size())
    IssueHead = 0;
  assert(IssueHead != IssueTail && "Circular buffer overflow");
}

bool CacheCapacityHazardRecognizer::canWaitLessThanInstr(unsigned InstrCount,
                                                         int Stalls) const {
  unsigned RemBytesScaled, RemInstrs;
  simulateAdvanceCycles(Stalls, RemBytesScaled, RemInstrs);
  return RemInstrs <= InstrCount;
}

bool CacheCapacityHazardRecognizer::canIssueBytes(unsigned Bytes,
                                                  int Stalls) const {
  // Scale incoming bytes to match the internal scaled representation.
  unsigned ScaledBytes = Bytes * BytesScaleFactor;
  // Clamp to ScaledCapacityBytes. Without this, an instruction whose footprint
  // exceeds the cache would report a hazard that can never be resolved.
  if (ScaledBytes > ScaledCapacityBytes) {
    LLVM_DEBUG(dbgs() << "L1Hazard: clamping probe footprint from " << Bytes
                      << " to capacity ("
                      << ScaledCapacityBytes / BytesScaleFactor
                      << ") bytes\n");
    ScaledBytes = ScaledCapacityBytes;
  }
  unsigned RemBytesScaled, RemInstrs;
  simulateAdvanceCycles(Stalls, RemBytesScaled, RemInstrs);
  return RemBytesScaled + ScaledBytes <= ScaledCapacityBytes;
}

ScheduleHazardRecognizer::HazardType
CacheCapacityHazardRecognizer::getHazardType(MachineInstr *MI, int Stalls) {
  assert(Stalls >= 0 && "Only top-down is implemented");
  if (SIInstrInfo::isWaitcnt(MI->getOpcode())) {
    auto VMCNT = getInstrVMCNT(MI, IsaVer);
    return !VMCNT || canWaitLessThanInstr(*VMCNT, Stalls) ? NoHazard
                                                          : NoopHazard;
  }
  if (static_cast<unsigned>(Stalls) < getBufferLoadWaitStates(*MI))
    return NoopHazard;
  unsigned CacheBytes = getEffectiveCacheBytes(MI);
  return canIssueBytes(CacheBytes, Stalls) ? NoHazard : NoopHazard;
}

ScheduleHazardRecognizer::HazardType
CacheCapacityHazardRecognizer::getHazardType(SUnit *SU, int Stalls) {
  return getHazardType(SU->getInstr(), Stalls);
}

unsigned
CacheCapacityHazardRecognizer::getHazardWaitStates(MachineInstr *MI) const {
  if (SIInstrInfo::isWaitcnt(MI->getOpcode())) {
    auto VMCNT = getInstrVMCNT(MI, IsaVer);
    if (!VMCNT || historySize() <= *VMCNT)
      return 0;
    unsigned SimHead = IssueHead, SimTail = IssueTail;
    unsigned SimUsed = ScaledUsedBytes;
    unsigned SimCycle = CurrentCycle;
    unsigned Remain =
        SimTail != SimHead ? IssueHistory[SimTail].ScaledBytes : 0;
    unsigned Wait = 0;
    while (SimTail != SimHead &&
           circularDistance(SimHead, SimTail, IssueHistory.size()) > *VMCNT) {
      drainOneCycle(ScaledDrainPerCycle, SimCycle, Latency, SimTail, SimHead,
                    IssueHistory, SimUsed, Remain);
      ++SimCycle;
      ++Wait;
    }
    return Wait;
  }
  unsigned BufferLoadWait = getBufferLoadWaitStates(*MI);
  unsigned Bytes = getEffectiveCacheBytes(MI);
  if (Bytes == 0)
    return BufferLoadWait;
  unsigned ScaledBytes =
      std::min(Bytes * BytesScaleFactor, ScaledCapacityBytes);
  if (ScaledUsedBytes + ScaledBytes <= ScaledCapacityBytes)
    return BufferLoadWait;
  unsigned SimHead = IssueHead, SimTail = IssueTail;
  unsigned SimUsed = ScaledUsedBytes;
  unsigned SimCycle = CurrentCycle;
  unsigned Remain = SimTail != SimHead ? IssueHistory[SimTail].ScaledBytes : 0;
  unsigned Wait = 0;
  while (SimUsed + ScaledBytes > ScaledCapacityBytes && SimTail != SimHead) {
    drainOneCycle(ScaledDrainPerCycle, SimCycle, Latency, SimTail, SimHead,
                  IssueHistory, SimUsed, Remain);
    ++SimCycle;
    ++Wait;
  }
  return std::max(Wait, BufferLoadWait);
}

void CacheCapacityHazardRecognizer::EmitInstruction(SUnit *SU) {
  return EmitInstruction(SU->getInstr());
}

void CacheCapacityHazardRecognizer::EmitInstruction(MachineInstr *MI) {
  if (SIInstrInfo::isWaitcnt(MI->getOpcode())) {
    auto VMCNT = getInstrVMCNT(MI, IsaVer);
    if (VMCNT)
      waitLessThanInstr(*VMCNT);
    return;
  }
  for (unsigned Wait = getBufferLoadWaitStates(*MI); Wait != 0; --Wait)
    AdvanceCycle();
  unsigned Bytes = getEffectiveCacheBytes(MI);
  if (Bytes != 0) {
    bool FillCache = FillOnFirstLoad && !HasIssuedLoad && MI->mayLoad();
    if (MI->mayLoad())
      HasIssuedLoad = true;
    issueBytes(Bytes, FillCache);
  }
  if (isPacedBufferLoad(*MI)) {
    ++BufferLoadsInBurst;
    unsigned Gap = L1BufferLoadIssueGap;
    if (BufferLoadsInBurst == L1BufferLoadBurstSize) {
      BufferLoadsInBurst = 0;
      Gap = L1BufferLoadBurstGap;
    }
    NextBufferLoadCycle = CurrentCycle + Gap;
    LLVM_DEBUG(dbgs() << "L1 buffer-load pacing: issued at " << CurrentCycle
                      << ", next eligible at " << NextBufferLoadCycle << ": "
                      << *MI);
  }
}

void CacheCapacityHazardRecognizer::drainOneCycle(
    unsigned ScaledDrainPerCycle, unsigned CurrCycle, unsigned Latency,
    unsigned &Tail, unsigned Head, ArrayRef<IssueEntry> History,
    unsigned &UsedBytes, unsigned &Remain) {
  unsigned Budget = ScaledDrainPerCycle;
  while (Budget && Tail != Head) {
    // Only drain entries that have matured (age >= Latency).
    if (CurrCycle - History[Tail].Cycle < Latency)
      break;
    unsigned Finished = std::min(Budget, Remain);
    Budget -= Finished;
    assert(UsedBytes >= Finished && "ScaledUsedBytes underflow");
    UsedBytes -= Finished;
    if (Finished == Remain) {
      if (++Tail == History.size())
        Tail = 0;
      Remain = Tail != Head ? History[Tail].ScaledBytes : 0;
    } else {
      Remain -= Finished;
      break;
    }
  }
}

void CacheCapacityHazardRecognizer::simulateAdvanceCycles(
    int Stalls, unsigned &RemBytesScaled, unsigned &RemInstrs) const {
  unsigned SimHead = IssueHead, SimTail = IssueTail;
  unsigned SimUsed = ScaledUsedBytes;
  unsigned SimCycle = CurrentCycle;
  unsigned Remain = SimTail != SimHead ? IssueHistory[SimTail].ScaledBytes : 0;
  while (Stalls > 0 && SimTail != SimHead) {
    drainOneCycle(ScaledDrainPerCycle, SimCycle, Latency, SimTail, SimHead,
                  IssueHistory, SimUsed, Remain);
    ++SimCycle;
    --Stalls;
  }
  RemBytesScaled = SimUsed;
  RemInstrs = circularDistance(SimHead, SimTail, IssueHistory.size());
}

void CacheCapacityHazardRecognizer::AdvanceCycle() {
  // Each cycle drains exactly ScaledDrainPerCycle scaled-units.
  // Unused drain capacity does not carry over to future cycles.
  unsigned Remain =
      IssueTail != IssueHead ? IssueHistory[IssueTail].ScaledBytes : 0;
  drainOneCycle(ScaledDrainPerCycle, CurrentCycle, Latency, IssueTail,
                IssueHead, IssueHistory, ScaledUsedBytes, Remain);
  // Persist any partial drain on the entry we stopped at.
  if (IssueTail != IssueHead)
    IssueHistory[IssueTail].ScaledBytes = Remain;
  ++CurrentCycle;
}

void CacheCapacityHazardRecognizer::RecedeCycle() {
  llvm_unreachable("Bottom-Up scheduling not implemented");
}

} // namespace AMDGPU
} // namespace llvm
