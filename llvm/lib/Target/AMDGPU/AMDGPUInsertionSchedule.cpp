//===- AMDGPUInsertionSchedule.cpp - Insertion scheduling engine ----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
/// \file
/// Places SUnits one at a time, in any order, at any cycle in their range.
//
//===----------------------------------------------------------------------===//

#include "AMDGPUInsertionSchedule.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/Printable.h"
#include "llvm/Support/raw_ostream.h"
#include <climits>
#include <functional>
#include <queue>

using namespace llvm;
using namespace llvm::AMDGPU;

#define DEBUG_TYPE "amdgpu-plumb-sched"

static constexpr int NegInf = INT_MIN;
static constexpr int PosInf = INT_MAX;

static bool isEdge(const SDep &D) {
  return !D.isWeak() && !D.getSUnit()->isBoundaryNode();
}

static Printable printBound(int V) {
  return Printable([V](raw_ostream &OS) {
    if (V == NegInf)
      OS << "-inf";
    else if (V == PosInf)
      OS << "+inf";
    else
      OS << V;
  });
}

InsertionSchedule::InsertionSchedule(ArrayRef<SUnit> SUnits,
                                     const SlotModel &Model)
    : SUnits(SUnits), Model(Model), TakesSlot(SUnits.size()),
      TopoIndex(SUnits.size()), Cycles(SUnits.size()), Asap(SUnits.size(), 0),
      Est(SUnits.size(), NegInf), Lst(SUnits.size(), PosInf) {
  // Kahn, smallest NodeNum first: mutations can add edges against NodeNum.
  std::vector<unsigned> NumPreds(SUnits.size());
  std::priority_queue<unsigned, std::vector<unsigned>, std::greater<unsigned>>
      Ready;
  for (const SUnit &SU : SUnits) {
    unsigned N = SU.NodeNum;
    assert(N == unsigned(&SU - SUnits.data()) && "SUnit not at its NodeNum");
    TakesSlot[N] = Model.takesSlot(SU);
    NumPreds[N] = count_if(SU.Preds, isEdge);
    if (!NumPreds[N])
      Ready.push(N);
  }
  while (!Ready.empty()) {
    unsigned N = Ready.top();
    Ready.pop();
    TopoIndex[N] = TopoOrder.size();
    TopoOrder.push_back(N);
    for (const SDep &D : SUnits[N].Preds)
      if (isEdge(D))
        Asap[N] = std::max(Asap[N],
                           Asap[D.getSUnit()->NodeNum] + int(D.getLatency()));
    for (const SDep &D : SUnits[N].Succs)
      if (isEdge(D) && !--NumPreds[D.getSUnit()->NodeNum])
        Ready.push(D.getSUnit()->NodeNum);
  }
  assert(TopoOrder.size() == SUnits.size() && "Cyclic dependence graph");
}

// Longest-path bounds from the placed SUnits, through unplaced ones.
void InsertionSchedule::computeRanges() {
  for (unsigned N : TopoOrder) {
    int E = NegInf;
    for (const SDep &D : SUnits[N].Preds) {
      if (!isEdge(D))
        continue;
      unsigned P = D.getSUnit()->NodeNum;
      int From = Cycles[P] ? *Cycles[P] : Est[P];
      if (From != NegInf)
        E = std::max(E, From + int(D.getLatency()));
    }
    Est[N] = E;
  }
  for (unsigned N : reverse(TopoOrder)) {
    int L = PosInf;
    for (const SDep &D : SUnits[N].Succs) {
      if (!isEdge(D))
        continue;
      unsigned S = D.getSUnit()->NodeNum;
      int To = Cycles[S] ? *Cycles[S] : Lst[S];
      if (To != PosInf)
        L = std::min(L, To - int(D.getLatency()));
    }
    Lst[N] = L;
  }
}

bool InsertionSchedule::isLegal(const SUnit &SU, int Cycle) const {
  if (TakesSlot[SU.NodeNum] && Slots.contains(Cycle))
    return false;
  return Model.canPlace(SU, Cycle, *this);
}

[[noreturn]] static void reportBrokenModel(const SUnit &SU) {
  reportFatalInternalError("amdgpu-plumb-sched: the SlotModel breaks its "
                           "contract, no legal cycle for SU(" +
                           Twine(SU.NodeNum) + ")");
}

// First legal cycle from Start in direction Dir; the contract bounds the walk.
int InsertionSchedule::scan(const SUnit &SU, int Start, int Dir) const {
  int Bound = Start;
  for (std::optional<int> C : Cycles)
    if (C)
      Bound = Dir > 0 ? std::max(Bound, *C) : std::min(Bound, *C);
  Bound += Dir * int(Model.maxShadow() + 1);
  for (int C = Start;; C += Dir) {
    if (isLegal(SU, C))
      return C;
    if (C == Bound)
      reportBrokenModel(SU);
  }
}

// Moves Block by Delta cycles; false if two slot-taking SUnits collide.
bool InsertionSchedule::shift(const BitVector &Block, int Delta) {
  for (unsigned I : Block.set_bits())
    *Cycles[I] += Delta;
  Slots.clear();
  bool Fits = true;
  for (const SUnit &SU : SUnits) {
    unsigned N = SU.NodeNum;
    if (Cycles[N] && TakesSlot[N])
      Fits &= Slots.try_emplace(*Cycles[N], &SU).second;
  }
  return Fits;
}

// Whether every SUnit of Block meets its edges and the model's rules.
bool InsertionSchedule::blockFits(const BitVector &Block) {
  computeRanges();
  for (unsigned I : Block.set_bits())
    if (*Cycles[I] < Est[I])
      return false;
  for (unsigned I : Block.set_bits())
    if (!Model.canPlace(SUnits[I], *Cycles[I], *this))
      return false;
  return true;
}

// Places SU after After, moving later SUnits away and then back as they fit.
int InsertionSchedule::openGap(const SUnit &SU, int After) {
  unsigned NumSUs = SUnits.size();
  BitVector Desc(NumSUs);
  Desc.set(SU.NodeNum);
  for (unsigned I : drop_begin(TopoOrder, TopoIndex[SU.NodeNum] + 1))
    Desc[I] = any_of(SUnits[I].Preds, [&](const SDep &D) {
      return isEdge(D) && Desc.test(D.getSUnit()->NodeNum);
    });
  // SU's placed successors may sit at After itself through 0-latency edges.
  BitVector Block(NumSUs);
  for (unsigned I = 0; I < NumSUs; ++I)
    Block[I] = Cycles[I] && (*Cycles[I] > After || Desc.test(I));

  const int Step = Model.maxShadow() + 1;
  // The SlotModel contract makes two steps enough; the rest is margin.
  constexpr int MaxSteps = 4;
  int K = 0;
  std::optional<int> C;
  while (!C) {
    if (K == MaxSteps * Step)
      reportBrokenModel(SU);
    K += Step;
    [[maybe_unused]] bool Moved = shift(Block, Step);
    assert(Moved && "Moving the block later cannot collide");
    if (!blockFits(Block))
      continue;
    for (int I = After + 1; I <= After + K && !C; ++I)
      if (isLegal(SU, I))
        C = I;
  }
  Cycles[SU.NodeNum] = *C;
  if (TakesSlot[SU.NodeNum])
    Slots[*C] = &SU;

  int D = K;
  for (; D > 0; --D) {
    if (shift(Block, -D) && blockFits(Block))
      break;
    shift(Block, D);
  }
  LLVM_DEBUG(dbgs() << "gap after " << After << ": +" << K << " -> +" << (K - D)
                    << '\n');
  return *C;
}

int InsertionSchedule::place(const SUnit &SU, unsigned Phase) {
  unsigned N = SU.NodeNum;
  assert(!Cycles[N] && "SUnit is already placed");
  int E = Est[N], L = Lst[N];
  StringRef Scan = "up";
  int C;
  if (E == NegInf && L == PosInf) {
    Scan = "asap";
    C = scan(SU, Asap[N], 1);
  } else if (E == NegInf) {
    Scan = "down";
    C = scan(SU, L, -1);
  } else {
    assert(E <= L && "Empty dependence range");
    C = E;
    while (C <= L && !isLegal(SU, C))
      ++C;
    if (C > L)
      C = openGap(SU, E);
  }
  if (!Cycles[N]) {
    Cycles[N] = C;
    if (TakesSlot[N])
      Slots[C] = &SU;
  }
  computeRanges();
  LLVM_DEBUG({
    dbgs() << "place SU(" << N << ") est=" << printBound(E)
           << " lst=" << printBound(L) << " scan=" << Scan << " -> " << C;
    if (Phase)
      dbgs() << " phase=" << Phase;
    dbgs() << '\n';
  });
  return C;
}

std::vector<unsigned> InsertionSchedule::placedInOrder() const {
  std::vector<unsigned> Order;
  for (unsigned N : TopoOrder)
    if (Cycles[N])
      Order.push_back(N);
  // Topological order breaks ties between SUnits sharing a cycle.
  llvm::stable_sort(
      Order, [&](unsigned A, unsigned B) { return *Cycles[A] < *Cycles[B]; });
  return Order;
}

std::vector<unsigned> InsertionSchedule::getOrder() const {
  assert(all_of(Cycles, [](std::optional<int> C) { return C.has_value(); }) &&
         "Not every SUnit is placed");
  return placedInOrder();
}

void InsertionSchedule::print(
    raw_ostream &OS, function_ref<std::string(const SUnit &)> Label) const {
  std::vector<unsigned> Order = placedInOrder();
  if (Order.empty())
    return;
  int First = *Cycles[Order.front()];
  for (unsigned N : Order)
    OS << (*Cycles[N] - First) << ": SU(" << N << ") " << Label(SUnits[N])
       << '\n';
}
