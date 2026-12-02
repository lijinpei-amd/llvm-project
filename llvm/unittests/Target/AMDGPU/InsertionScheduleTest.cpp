//===- InsertionScheduleTest.cpp - Insertion scheduling engine tests ------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "AMDGPUInsertionSchedule.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/Sequence.h"
#include "llvm/CodeGen/ScheduleDAG.h"
#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"
#include <climits>
#include <cstdlib>
#include <random>

using namespace llvm;
using namespace llvm::AMDGPU;

namespace {

class FakeSlotModel final : public SlotModel {
public:
  // Absolute cycles break the SlotModel contract; tests keep them few.
  DenseSet<int> Forbidden;
  DenseSet<unsigned> Free;
  // Slot-taking SUnits that keep more than MaxShadow cycles from each other.
  DenseSet<unsigned> Heavy;
  unsigned MaxShadow = 2;
  // Cycles above Ceiling are illegal, which breaks the SlotModel contract.
  int Ceiling = INT_MAX;

  bool takesSlot(const SUnit &SU) const override {
    return !Free.contains(SU.NodeNum);
  }
  bool canPlace(const SUnit &SU, int Cycle,
                const InsertionSchedule &S) const override {
    if (Forbidden.contains(Cycle) || Cycle > Ceiling)
      return false;
    if (!Heavy.contains(SU.NodeNum))
      return true;
    for (int C = Cycle - int(MaxShadow); C <= Cycle + int(MaxShadow); ++C) {
      const SUnit *Op = S.getSlot(C);
      if (Op && Op != &SU && Heavy.contains(Op->NodeNum))
        return false;
    }
    return true;
  }
  unsigned maxShadow() const override { return MaxShadow; }
};

std::vector<SUnit> makeSUnits(unsigned N) {
  std::vector<SUnit> SUs;
  SUs.reserve(N);
  for (unsigned I = 0; I < N; ++I)
    SUs.emplace_back(static_cast<MachineInstr *>(nullptr), I);
  return SUs;
}

void addEdge(std::vector<SUnit> &SUs, unsigned A, unsigned B, unsigned Lat) {
  SDep D(&SUs[A], SDep::Artificial);
  D.setLatency(Lat);
  SUs[B].addPred(D);
}

TEST(InsertionSchedule, PlacesUnconstrainedNodeAtAsap) {
  std::vector<SUnit> SUs = makeSUnits(2);
  addEdge(SUs, 0, 1, 3);
  FakeSlotModel Model;
  InsertionSchedule S(SUs, Model);
  EXPECT_EQ(S.place(SUs[1]), 3);
  EXPECT_EQ(S.place(SUs[0]), 0);
}

TEST(InsertionSchedule, RangesSeeThroughUnplacedNodes) {
  std::vector<SUnit> SUs = makeSUnits(3);
  addEdge(SUs, 0, 1, 2);
  addEdge(SUs, 1, 2, 2);
  FakeSlotModel Model;
  InsertionSchedule S(SUs, Model);
  EXPECT_EQ(S.place(SUs[0]), 0);
  EXPECT_EQ(S.place(SUs[2]), 4);
  EXPECT_EQ(S.getEst(SUs[1]), 2);
  EXPECT_EQ(S.getLst(SUs[1]), 2);
}

TEST(InsertionSchedule, ScansDownFromLst) {
  std::vector<SUnit> SUs = makeSUnits(3);
  addEdge(SUs, 0, 2, 1);
  addEdge(SUs, 1, 2, 1);
  FakeSlotModel Model;
  InsertionSchedule S(SUs, Model);
  EXPECT_EQ(S.place(SUs[2]), 1);
  EXPECT_EQ(S.place(SUs[0]), 0);
  EXPECT_EQ(S.place(SUs[1]), -1);
  EXPECT_EQ(S.getOrder(), (std::vector<unsigned>{1, 0, 2}));

  std::string Table;
  raw_string_ostream OS(Table);
  S.print(OS, [](const SUnit &) { return std::string("op"); });
  EXPECT_EQ(Table, "0: SU(1) op\n1: SU(0) op\n2: SU(2) op\n");
}

TEST(InsertionSchedule, SkipsForbiddenCycles) {
  std::vector<SUnit> SUs = makeSUnits(1);
  FakeSlotModel Model;
  Model.Forbidden = {0, 1};
  InsertionSchedule S(SUs, Model);
  EXPECT_EQ(S.place(SUs[0]), 2);
}

TEST(InsertionSchedule, FreeNodesShareCycles) {
  std::vector<SUnit> SUs = makeSUnits(2);
  FakeSlotModel Model;
  Model.Free = {1};
  InsertionSchedule S(SUs, Model);
  EXPECT_EQ(S.place(SUs[0]), 0);
  EXPECT_EQ(S.place(SUs[1]), 0);
  EXPECT_EQ(S.getSlot(0), &SUs[0]);
  EXPECT_EQ(S.getOrder(), (std::vector<unsigned>{0, 1}));
}

TEST(InsertionSchedule, OpensAndClosesGap) {
  std::vector<SUnit> SUs = makeSUnits(3);
  addEdge(SUs, 0, 1, 1);
  addEdge(SUs, 1, 2, 1);
  FakeSlotModel Model;
  Model.Forbidden = {1};
  InsertionSchedule S(SUs, Model);
  EXPECT_EQ(S.place(SUs[0]), 0);
  EXPECT_EQ(S.place(SUs[2]), 2);
  EXPECT_EQ(S.place(SUs[1]), 2);
  EXPECT_EQ(S.getCycle(SUs[2]), 3);
  EXPECT_EQ(S.getOrder(), (std::vector<unsigned>{0, 1, 2}));
}

TEST(InsertionSchedule, HandlesEdgesAgainstNodeNum) {
  std::vector<SUnit> SUs = makeSUnits(3);
  addEdge(SUs, 2, 0, 1);
  addEdge(SUs, 0, 1, 1);
  FakeSlotModel Model;
  InsertionSchedule S(SUs, Model);
  EXPECT_EQ(S.place(SUs[1]), 2);
  EXPECT_EQ(S.place(SUs[0]), 1);
  EXPECT_EQ(S.place(SUs[2]), 0);
  EXPECT_EQ(S.getOrder(), (std::vector<unsigned>{2, 0, 1}));
}

TEST(InsertionSchedule, BrokenModelStopsGap) {
  std::vector<SUnit> SUs = makeSUnits(3);
  addEdge(SUs, 0, 1, 1);
  addEdge(SUs, 1, 2, 1);
  FakeSlotModel Model;
  Model.Forbidden = {1};
  Model.Ceiling = 2;
  InsertionSchedule S(SUs, Model);
  EXPECT_EQ(S.place(SUs[0]), 0);
  EXPECT_EQ(S.place(SUs[2]), 2);
  EXPECT_DEATH_IF_SUPPORTED(S.place(SUs[1]),
                            "SlotModel breaks its contract, no legal cycle "
                            "for SU\\(1\\)");
}

TEST(InsertionSchedule, BrokenModelStopsScan) {
  std::vector<SUnit> SUs = makeSUnits(1);
  FakeSlotModel Model;
  Model.Ceiling = -1;
  InsertionSchedule S(SUs, Model);
  EXPECT_DEATH_IF_SUPPORTED(S.place(SUs[0]), "no legal cycle for SU\\(0\\)");
}

TEST(InsertionSchedule, HeavyNodesKeepApart) {
  std::vector<SUnit> SUs = makeSUnits(3);
  addEdge(SUs, 0, 1, 1);
  FakeSlotModel Model;
  Model.Heavy = {0, 1, 2};
  InsertionSchedule S(SUs, Model);
  EXPECT_EQ(S.place(SUs[0]), 0);
  EXPECT_EQ(S.place(SUs[1]), 3);
  EXPECT_EQ(S.place(SUs[2]), 6);
}

// Without Heavy SUnits the model ignores S; with them it reads S.
void checkRandomPlacement(bool UseHeavy) {
  constexpr unsigned N = 30;
  std::mt19937 Rng(1);
  for (unsigned Iter = 0; Iter < 200; ++Iter) {
    SCOPED_TRACE(Iter);
    std::vector<SUnit> SUs = makeSUnits(N);
    // A few swaps make some edges run from a higher to a lower NodeNum.
    SmallVector<unsigned> Topo = to_vector(seq(0u, N));
    for (unsigned I = 0; I < 3; ++I)
      std::swap(Topo[Rng() % N], Topo[Rng() % N]);
    for (unsigned B = 1; B < N; ++B)
      for (unsigned A = 0; A < B; ++A)
        if (Rng() % 8 == 0)
          addEdge(SUs, Topo[A], Topo[B], Rng() % 5);
    FakeSlotModel Model;
    for (unsigned I = 0; I < N; ++I) {
      if (Rng() % 5 == 0)
        Model.Free.insert(I);
      else if (UseHeavy && Rng() % 3 == 0)
        Model.Heavy.insert(I);
    }
    SmallVector<unsigned> PlaceOrder = to_vector(seq(0u, N));
    llvm::shuffle(PlaceOrder.begin(), PlaceOrder.end(), Rng);

    InsertionSchedule S(SUs, Model);
    for (unsigned I : PlaceOrder) {
      int C = S.place(SUs[I]);
      EXPECT_EQ(S.getCycle(SUs[I]), C);
    }

    std::vector<int> Cycle(N);
    for (unsigned I = 0; I < N; ++I)
      Cycle[I] = S.getCycle(SUs[I]).value();
    DenseSet<int> Used;
    for (unsigned I = 0; I < N; ++I) {
      if (Model.Free.contains(I))
        continue;
      EXPECT_TRUE(Used.insert(Cycle[I]).second) << "SU(" << I << ")";
      EXPECT_EQ(S.getSlot(Cycle[I]), &SUs[I]);
    }
    for (unsigned A : Model.Heavy)
      for (unsigned B : Model.Heavy)
        if (A < B)
          EXPECT_GT(std::abs(Cycle[A] - Cycle[B]), int(Model.MaxShadow))
              << "SU(" << A << ") and SU(" << B << ")";

    std::vector<unsigned> Order = S.getOrder();
    ASSERT_EQ(Order.size(), N);
    std::vector<unsigned> Pos(N, N);
    for (unsigned I = 0; I < N; ++I)
      Pos[Order[I]] = I;
    EXPECT_TRUE(none_of(Pos, [](unsigned P) { return P == N; }));
    for (const SUnit &SU : SUs) {
      for (const SDep &D : SU.Preds) {
        unsigned P = D.getSUnit()->NodeNum;
        EXPECT_GE(Cycle[SU.NodeNum], Cycle[P] + int(D.getLatency()))
            << "SU(" << P << ") -> SU(" << SU.NodeNum << ")";
        EXPECT_LT(Pos[P], Pos[SU.NodeNum]);
      }
    }
  }
}

TEST(InsertionSchedule, RandomPlacementKeepsInvariants) {
  checkRandomPlacement(/*UseHeavy=*/false);
}

TEST(InsertionSchedule, RandomPlacementKeepsNeighbourRule) {
  checkRandomPlacement(/*UseHeavy=*/true);
}

} // namespace
