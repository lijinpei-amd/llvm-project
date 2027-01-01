//===- GCNPlumbLDSAlias.cpp - Infer loop-local LDS alias scopes -----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "GCNPlumbRegionPlanner.h"
#include "GCNSubtarget.h"
#include "llvm/ADT/SmallBitVector.h"
#include "llvm/Analysis/ConstantFolding.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/IntrinsicsAMDGPU.h"
#include "llvm/IR/MDBuilder.h"
#include "llvm/IR/PatternMatch.h"

using namespace llvm;
using namespace llvm::PatternMatch;

namespace {

struct Iterations {
  PHINode *IV;
  unsigned First, Count;
};

static std::optional<Iterations> getIterations(Loop &L) {
  BasicBlock *Preheader = L.getLoopPreheader();
  BasicBlock *Latch = L.getLoopLatch();
  if (!Preheader || !Latch || !L.isInnermost())
    return std::nullopt;
  auto *Br = dyn_cast<CondBrInst>(Latch->getTerminator());
  if (!Br || Br->getSuccessor(1) != L.getHeader() ||
      L.contains(Br->getSuccessor(0)))
    return std::nullopt;
  auto *Cmp = dyn_cast<ICmpInst>(Br->getCondition());
  if (!Cmp || Cmp->getPredicate() != ICmpInst::ICMP_EQ)
    return std::nullopt;
  Value *Next = Cmp->getOperand(0);
  auto *End = dyn_cast<ConstantInt>(Cmp->getOperand(1));
  PHINode *IV;
  if (!End || !Next->getType()->isIntegerTy(32) ||
      !match(Next, m_Add(m_Phi(IV), m_One())) ||
      IV->getParent() != L.getHeader() || IV->getNumIncomingValues() != 2 ||
      IV->getIncomingValueForBlock(Latch) != Next)
    return std::nullopt;
  auto *Start = dyn_cast<ConstantInt>(IV->getIncomingValueForBlock(Preheader));
  if (!Start || Start->getZExtValue() >= End->getZExtValue())
    return std::nullopt;
  unsigned First = Start->getZExtValue(), Count = End->getZExtValue() - First;
  if (Count > 512)
    return std::nullopt;
  return Iterations{IV, First, Count};
}

// Evaluate only integer expressions in one variable, either the IV or X.
class IndexEvaluator {
  const DataLayout &DL;
  const Iterations &Range;
  DenseMap<Value *, ConstantInt *> Cache;
  unsigned Index;
  bool ForLane;

public:
  IndexEvaluator(const DataLayout &DL, const Iterations &Range)
      : DL(DL), Range(Range) {}

  void reset(unsigned I, bool Lane) {
    Cache.clear();
    Index = I;
    ForLane = Lane;
  }

  ConstantInt *evaluate(Value *V, unsigned Depth = 0) {
    if (auto *C = dyn_cast<ConstantInt>(V))
      return C;
    if (auto It = Cache.find(V); It != Cache.end())
      return It->second;
    auto *I = dyn_cast<Instruction>(V);
    if (!I || !I->getType()->isIntegerTy() ||
        I->getType()->getIntegerBitWidth() > 32 || Depth >= 32)
      return nullptr;
    ConstantInt *Result = nullptr;
    if (!ForLane && I == Range.IV)
      Result = ConstantInt::get(cast<IntegerType>(I->getType()),
                                Range.First + Index);
    else if (ForLane &&
             match(V, m_Intrinsic<Intrinsic::amdgcn_workitem_id_x>()))
      Result = ConstantInt::get(cast<IntegerType>(I->getType()), Index);
    else if (ForLane &&
             match(V, m_Intrinsic<Intrinsic::amdgcn_readfirstlane>(
                          m_LShr(m_Intrinsic<Intrinsic::amdgcn_workitem_id_x>(),
                                 m_SpecificInt(6)))))
      Result = ConstantInt::get(cast<IntegerType>(I->getType()), Index / 64);
    else if (isa<BinaryOperator, TruncInst, SExtInst, ZExtInst>(I)) {
      SmallVector<Constant *, 2> Ops;
      for (Value *Arg : I->operands()) {
        auto *Op = evaluate(Arg, Depth + 1);
        if (!Op)
          return nullptr;
        Ops.push_back(Op);
      }
      Result =
          dyn_cast_or_null<ConstantInt>(ConstantFoldInstOperands(I, Ops, DL));
    }
    Cache[V] = Result;
    return Result;
  }
};

struct Access {
  Instruction *Inst;
  Value *Ptr;
  unsigned Bytes;
  Value *Resource = nullptr;
  SmallVector<std::pair<Value *, unsigned>, 4> LaneTerms, IterTerms;
  SmallVector<unsigned, 0> Page;
  unsigned Lo = UINT_MAX, Hi = 0, Previous = 0;

  Access(Instruction *Inst, Value *Ptr, unsigned Bytes,
         Value *Resource = nullptr)
      : Inst(Inst), Ptr(Ptr), Bytes(Bytes), Resource(Resource) {}

  void appendScope(unsigned Kind, MDNode *List) const {
    Inst->setMetadata(Kind, MDNode::concatenate(Inst->getMetadata(Kind), List));
  }

  bool decompose(const Loop &L, const DataLayout &DL, GlobalVariable *&Base,
                 unsigned Limit) {
    Value *P = Ptr;
    while (auto *GEP = dyn_cast<GEPOperator>(P)) {
      if (GEP->getNumIndices() != 1 ||
          LaneTerms.size() + IterTerms.size() >= 16)
        return false;
      Value *Idx = GEP->getOperand(1);
      TypeSize Stride = DL.getTypeAllocSize(GEP->getSourceElementType());
      if (!Idx->getType()->isIntegerTy(32) || Stride.isScalable() ||
          Stride.getFixedValue() > Limit)
        return false;
      auto &Terms = L.isLoopInvariant(Idx) ? LaneTerms : IterTerms;
      Terms.emplace_back(Idx, Stride.getFixedValue());
      P = GEP->getPointerOperand();
    }
    auto *GV = dyn_cast<GlobalVariable>(P);
    if (!GV || (Base && Base != GV) ||
        GV->getAddressSpace() != AMDGPUAS::LOCAL_ADDRESS ||
        GV->getAlign().valueOrOne() < Align(16))
      return false;
    Base = GV;
    return true;
  }

  bool accumulate(IndexEvaluator &Eval, unsigned I, bool Lane, unsigned Limit) {
    uint64_t Offset = 0;
    for (auto [Idx, Scale] : Lane ? LaneTerms : IterTerms) {
      ConstantInt *N = Eval.evaluate(Idx);
      if (!N || N->isNegative())
        return false;
      Offset += N->getZExtValue() * Scale;
      if (Offset >= Limit)
        return false;
    }
    if (Resource && Offset % 16)
      return false;
    if (Lane) {
      if (Resource && I % 64 && Previous != Offset)
        return false;
      Previous = Offset;
      Lo = std::min(Lo, Previous);
      Hi = std::max(Hi, Previous + Bytes);
    } else {
      if (Offset + Hi > Limit)
        return false;
      Page.push_back(Offset);
    }
    return true;
  }

  bool disjoint(const Access &Other) const {
    for (auto [A, B] : zip_equal(Page, Other.Page))
      if (A + Lo < B + Other.Hi && B + Other.Lo < A + Hi)
        return false;
    return true;
  }
};

static bool inferForHeader(Loop &L, Iterations Range, unsigned Threads,
                           unsigned Limit) {
  BasicBlock &BB = *L.getHeader();
  const DataLayout &DL = BB.getDataLayout();
  Instruction *Wait = nullptr;
  bool Barrier = false, Mark = false;
  SmallVector<Access, 4> Copies, Reads;
  for (Instruction &I : BB) {
    auto *II = dyn_cast<IntrinsicInst>(&I);
    auto ID = II ? II->getIntrinsicID() : Intrinsic::not_intrinsic;
    if (ID == Intrinsic::amdgcn_wait_asyncmark) {
      if (Wait)
        return false;
      Wait = &I;
    }
    if (!Wait)
      continue;
    if (ID == Intrinsic::amdgcn_s_barrier) {
      if (Barrier)
        return false;
      Barrier = true;
    }
    if (!Barrier)
      continue;
    if (ID == Intrinsic::amdgcn_raw_ptr_buffer_load_async_lds) {
      if (!match(II->getArgOperand(2), m_SpecificInt(16)) ||
          !match(II->getArgOperand(4), m_Zero()) ||
          !match(II->getArgOperand(5), m_Zero()) ||
          !match(II->getArgOperand(6), m_Zero()))
        return false;
      Copies.push_back(
          {&I, II->getArgOperand(1), 16 * 64, II->getArgOperand(0)});
    } else if (ID == Intrinsic::amdgcn_asyncmark)
      Mark = true;
    else if (ID == Intrinsic::amdgcn_ds_read_tr16_b64)
      Reads.push_back({&I, II->getArgOperand(0), 8});
    else if (auto *Load = dyn_cast<LoadInst>(&I);
             Load && Load->isSimple() &&
             Load->getPointerAddressSpace() == AMDGPUAS::LOCAL_ADDRESS) {
      TypeSize Size = DL.getTypeStoreSize(Load->getType());
      if (Size.isScalable() || Size.getFixedValue() > 16 || Size.isZero())
        return false;
      Reads.push_back(
          {&I, Load->getPointerOperand(), unsigned(Size.getFixedValue())});
    }
    if (Copies.size() + Reads.size() > 256)
      return false;
  }
  if (!Mark || Copies.empty() || Reads.empty())
    return false;

  GlobalVariable *Base = nullptr;
  auto Accesses = concat<Access>(Copies, Reads);
  for (Access &A : Accesses)
    if (!A.decompose(L, DL, Base, Limit))
      return false;
  Type *Ty = Base->getValueType();
  if (auto *STy = dyn_cast<StructType>(Ty); STy && STy->getNumElements() == 1)
    Ty = STy->getElementType(0);
  auto *Array = dyn_cast<ArrayType>(Ty);
  if (!Array || !Array->getElementType()->isIntegerTy(8))
    return false;
  if (Base->isDeclaration()) {
    if (Array->getNumElements())
      return false;
  } else {
    if (!Base->hasInternalLinkage() || Array->getNumElements() > Limit)
      return false;
    Limit = Array->getNumElements();
  }

  // The address separates into a lane offset and a uniform iteration offset.
  IndexEvaluator Eval(DL, Range);
  for (bool Lane : {true, false}) {
    for (unsigned I = 0; I < (Lane ? Threads : Range.Count); ++I) {
      Eval.reset(I, Lane);
      for (Access &A : Accesses)
        if (!A.accumulate(Eval, I, Lane, Limit))
          return false;
    }
  }

  MDBuilder MD(BB.getContext());
  IRBuilder<> Builder(Wait);
  auto *Domain = MD.createAnonymousAliasScopeDomain("amdg.LDSRing.loop");
  struct CopyScope {
    Value *Resource;
    SmallBitVector SafeReads;
    MDNode *List;
  };
  SmallVector<CopyScope> Scopes;
  for (const Access &Copy : Copies) {
    SmallBitVector Safe(Reads.size());
    for (auto [Index, Read] : enumerate(Reads))
      if (Copy.disjoint(Read))
        Safe.set(Index);
    if (Safe.none())
      continue;
    auto It = llvm::find_if(Scopes, [&](const CopyScope &S) {
      return S.Resource == Copy.Resource && S.SafeReads == Safe;
    });
    if (It != Scopes.end()) {
      Copy.appendScope(LLVMContext::MD_alias_scope, It->List);
      continue;
    }
    MDNode *Scope = MD.createAnonymousAliasScope(Domain, "amdg.LDSRing.dma");
    MDNode *List = MDNode::get(BB.getContext(), {Scope});
    Builder.CreateNoAliasScopeDeclaration(List);
    Copy.appendScope(LLVMContext::MD_alias_scope, List);
    for (unsigned Index : Safe.set_bits())
      Reads[Index].appendScope(LLVMContext::MD_noalias, List);
    Scopes.push_back({Copy.Resource, std::move(Safe), List});
  }
  return !Scopes.empty();
}

} // namespace

bool PlumbModel::inferLDSAliasScopes(Function &F, const GCNSubtarget &ST,
                                     const DominatorTree *DT) {
  if (F.getCallingConv() != CallingConv::AMDGPU_KERNEL ||
      F.getDataLayout().getIndexSizeInBits(AMDGPUAS::LOCAL_ADDRESS) != 32 ||
      ST.getReqdWorkGroupSize(F, 1) != 1 || ST.getReqdWorkGroupSize(F, 2) != 1)
    return false;
  unsigned Threads = ST.getReqdWorkGroupSize(F, 0).value_or(0);
  if (!Threads || Threads > 1024 || Threads % 64)
    return false;
  DominatorTree LocalDT;
  if (!DT) {
    LocalDT.recalculate(F);
    DT = &LocalDT;
  }
  LoopInfo LI(*DT);
  bool Changed = false;
  for (Loop *L : LI.getLoopsInPreorder()) {
    auto Range = getIterations(*L);
    if (!Range || any_of(*L->getHeader(), [](const Instruction &I) {
          return isa<NoAliasScopeDeclInst>(I);
        }))
      continue;
    Changed |=
        inferForHeader(*L, *Range, Threads, ST.getAddressableLocalMemorySize());
  }
  return Changed;
}
