//===-- V6ClangLoopPointerInduction.cpp - Replace base+counter with pointers --===//
//
// Part of the V6CLANG backend for LLVM.
//
// IR-level FunctionPass that converts loop address patterns from
// base+counter form to running pointer form:
//
//   Before: %addr = gep @array, %counter
//           load/store %addr
//
//   After:  %ptr = phi [@array, preheader], [%next, latch]
//           load/store %ptr
//           %next = gep %ptr, 1
//
// On the 8080, base+counter requires LXI+DAD (24cc) per iteration per array,
// while running pointers only need INX (8cc). For a two-array loop this
// saves ~100+ cc per iteration.
//
// This pass runs after LLVM's Loop Strength Reduction, which does not
// generate running-pointer IVs because its DoInitialMatch always decomposes
// AddRecs with non-zero starts into separate loop-invariant + counter
// registers.
//
// Toggle: -v6clang-disable-loop-pointer-induction
//
//===----------------------------------------------------------------------===//

#include "V6Clang.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/Pass.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/KnownBits.h"

using namespace llvm;

#define DEBUG_TYPE "v6clang-loop-pointer-induction"

static cl::opt<bool> DisableLoopPointerInduction(
    "v6clang-disable-loop-pointer-induction",
    cl::desc("Disable V6CLANG loop base+counter to pointer induction conversion"),
    cl::init(false), cl::Hidden);

namespace {

class V6ClangLoopPointerInduction : public FunctionPass {
public:
  static char ID;
  V6ClangLoopPointerInduction() : FunctionPass(ID) {}

  StringRef getPassName() const override {
    return "V6CLANG Loop Pointer Induction";
  }

  bool runOnFunction(Function &F) override;

  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.addRequired<LoopInfoWrapperPass>();
    AU.addRequired<ScalarEvolutionWrapperPass>();
  }

private:
  SmallPtrSet<PHINode *, 4> DistanceCandidates;
  PHINode *findCounterIV(Loop *L, Value *&Step);

  /// Try to convert a GEP that uses the counter IV into a running pointer.
  bool convertGEP(Loop *L, PHINode *CounterIV, Value *Step,
                  GetElementPtrInst *GEP, PHINode *&CreatedPhi);

  /// Process a single loop.
  bool processLoop(Loop *L);

  /// Try to rewrite the loop exit condition to use a pointer IV.
  bool rewriteExitCondition(Loop *L, PHINode *CounterIV, Value *Step,
                            PHINode *PtrPhi, Value *PtrBase);
};

} // end anonymous namespace

char V6ClangLoopPointerInduction::ID = 0;

PHINode *V6ClangLoopPointerInduction::findCounterIV(Loop *L, Value *&Step) {
  BasicBlock *Header = L->getHeader();
  BasicBlock *Latch = L->getLoopLatch();
  BasicBlock *Preheader = L->getLoopPreheader();
  if (!Latch || !Preheader)
    return nullptr;

  for (PHINode &PN : Header->phis()) {
    // LSR can put a separate i8 value recurrence before the address IV.
    // Only a pointer-width index advances modulo the address space.
    if (!PN.getType()->isIntegerTy(16))
      continue;

    if (!llvm::any_of(PN.users(), [](User *U) { return isa<GetElementPtrInst>(U); }))
      continue;

    // The initial index need not be zero, e.g. a fill starting at buf+100.
    Value *LatchVal = PN.getIncomingValueForBlock(Latch);
    auto *AddInst = dyn_cast<BinaryOperator>(LatchVal);
    if (!AddInst || AddInst->getOpcode() != Instruction::Add)
      continue;

    // The stride can be a value computed by an enclosing loop.
    Value *Other = nullptr;
    if (AddInst->getOperand(0) == &PN)
      Other = AddInst->getOperand(1);
    else if (AddInst->getOperand(1) == &PN)
      Other = AddInst->getOperand(0);
    else
      continue;

    auto *StepCI = dyn_cast<ConstantInt>(Other);
    if (!L->isLoopInvariant(Other) ||
        (StepCI && (StepCI->isNegative() || StepCI->isZero())))
      continue;
    // An ordered exit still needs the index. Avoid an extra pointer if
    // another recurrence already competes with it and the variable stride.
    if (!StepCI && !llvm::hasSingleElement(Header->phis()))
      continue;
    if (StepCI && !StepCI->isOne() &&
        PN.getIncomingValueForBlock(Preheader) !=
            ConstantInt::get(PN.getType(), 0))
      continue;

    Step = Other;
    return &PN;
  }
  return nullptr;
}

bool V6ClangLoopPointerInduction::convertGEP(Loop *L, PHINode *CounterIV,
                                           Value *Step,
                                           GetElementPtrInst *GEP,
                                           PHINode *&CreatedPhi) {
  Value *Base = nullptr;
  Value *Index = nullptr;

  // Match: gep i8, ptr @global, i16 %counter  (1-index)
  // or:    gep [N x i8], ptr @global, i16 0, i16 %counter  (2-index)
  if (GEP->getNumIndices() == 1) {
    Base = GEP->getPointerOperand();
    Index = GEP->getOperand(1);
  } else if (GEP->getNumIndices() == 2) {
    Base = GEP->getPointerOperand();
    // First index must be constant 0 (no array-of-arrays offset).
    auto *FirstIdx = dyn_cast<ConstantInt>(GEP->getOperand(1));
    if (!FirstIdx || !FirstIdx->isZero())
      return false;
    Index = GEP->getOperand(2);
  } else {
    return false;
  }

  // The index must be the counter IV.
  if (Index != CounterIV || !GEP->getResultElementType()->isIntegerTy(8))
    return false;

  // The base must be loop-invariant (typically a global or alloca).
  if (!L->isLoopInvariant(Base))
    return false;

  // All users of the GEP must be in the loop.
  for (User *U : GEP->users()) {
    auto *UI = dyn_cast<Instruction>(U);
    if (!UI || !L->contains(UI))
      return false;
  }

  BasicBlock *Header = L->getHeader();
  BasicBlock *Latch = L->getLoopLatch();
  BasicBlock *Preheader = L->getLoopPreheader();

  // Create the running pointer phi.
  IRBuilder<> Builder(Header, Header->getFirstInsertionPt());
  PHINode *PtrPhi = Builder.CreatePHI(GEP->getType(), 2, "ptr.iv");

  IRBuilder<> PreBuilder(Preheader->getTerminator());
  Value *Start = CounterIV->getIncomingValueForBlock(Preheader);
  PtrPhi->addIncoming(PreBuilder.CreateGEP(PreBuilder.getInt8Ty(), Base, Start),
                      Preheader);

  // Step: gep ptr, Step at the end of the latch block.
  IRBuilder<> LatchBuilder(Latch->getTerminator());
  Value *NextPtr = LatchBuilder.CreateGEP(
      Type::getInt8Ty(GEP->getContext()), PtrPhi, Step, "ptr.next");

  PtrPhi->addIncoming(NextPtr, Latch);

  // Replace all uses of the GEP with the pointer phi.
  GEP->replaceAllUsesWith(PtrPhi);
  GEP->eraseFromParent();

  CreatedPhi = PtrPhi;
  return true;
}

// The low-byte test already loops on nonzero. Count completed groups only
// on its exit edge so that the hot path needs no extra instructions.
static void countGroups(BranchInst *Br, BasicBlock *Pre, Value *Groups) {
  BasicBlock *Body = Br->getParent();
  unsigned ExitIndex = Br->getSuccessor(0) == Body ? 1 : 0;
  BasicBlock *Exit = Br->getSuccessor(ExitIndex);
  BasicBlock *Carry = BasicBlock::Create(Body->getContext(), "count.high",
                                        Body->getParent(), Exit);
  Br->setSuccessor(ExitIndex, Carry);
  IRBuilder<> B(Carry);
  auto *Hi = PHINode::Create(B.getInt8Ty(), 3, "count.hi", &Body->front());
  Hi->addIncoming(Groups, Pre);
  Hi->addIncoming(Hi, Body);
  Value *HiNext = B.CreateSub(Hi, B.getInt8(1));
  auto *HighBranch = B.CreateCondBr(B.CreateICmpNE(HiNext, B.getInt8(0)), Body, Exit);
  HighBranch->setMetadata(LLVMContext::MD_loop, Br->getMetadata(LLVMContext::MD_loop));
  for (PHINode &PN : Body->phis())
    PN.addIncoming(&PN == Hi ? HiNext : PN.getIncomingValueForBlock(Body), Carry);
  Exit->replacePhiUsesWith(Body, Carry);
}

// Keep the full cursor step, including carry at the one-past address.
static void selectPageWindow(IRBuilder<> &B, PHINode *Cursor, Value *Base,
                             unsigned Stride, unsigned Span, Value *&Next,
                             Value *&Limit) {
  const DataLayout &DL = Cursor->getModule()->getDataLayout();
  if (Base->getType()->getPointerAddressSpace() != 0 ||
      DL.isNonIntegralPointerType(Base->getType()) ||
      DL.getPointerTypeSizeInBits(Base->getType()) != 16 ||
      DL.getIndexTypeSizeInBits(Base->getType()) != 16 || !Stride ||
      Span < 2 || Span > 256 || Stride >= Span || Span % Stride)
    return;

  KnownBits Low = computeKnownBits(Base, DL).trunc(8);
  bool Fixed = Low.isConstant();
  // A runtime-selected, naturally aligned tile ends when its within-tile
  // bits first return to zero. The page itself need not be constant.
  if (Fixed) {
    if (Low.getConstant().getZExtValue() + Span > 256)
      return;
  } else if (!isPowerOf2_32(Span) ||
             Low.countMinTrailingZeros() < Log2_32(Span)) {
    return;
  }

  auto Fits = [&](User *U, Value *Ptr, unsigned Offset) {
    auto *I = dyn_cast<Instruction>(U);
    if (!I || !isa<LoadInst, StoreInst>(I) ||
        getLoadStorePointerOperand(I) != Ptr)
      return false;
    TypeSize Width = DL.getTypeStoreSize(getLoadStoreType(I));
    return !Width.isScalable() && Width.getFixedValue() <= Stride - Offset;
  };
  SmallVector<std::pair<GetElementPtrInst *, unsigned>, 4> Fields;
  for (User *U : Cursor->users()) {
    if (U == Next || Fits(U, Cursor, 0))
      continue;
    auto *Field = dyn_cast<GetElementPtrInst>(U);
    APInt Offset(16, 0);
    if (!Field || Field->getPointerOperand() != Cursor ||
        !Field->accumulateConstantOffset(DL, Offset) || Offset.uge(Stride) ||
        !llvm::all_of(Field->users(), [&](User *Use) {
          return Fits(Use, Field, Offset.getZExtValue());
        }))
      return;
    // One or two INX instructions are cheaper than rebuilding the address.
    if (Fixed && Low.getConstant().isZero() && Offset.uge(3))
      Fields.emplace_back(Field, Offset.getZExtValue());
  }

  for (auto [Field, Bias] : Fields) {
    IRBuilder<> F(Field);
    auto *Byte = F.CreateAdd(F.CreatePtrToInt(Cursor, B.getInt8Ty()),
                             B.getInt8(Bias));
    Field->replaceAllUsesWith(F.CreateGEP(B.getInt8Ty(), Base,
                                          F.CreateZExt(Byte, B.getInt16Ty())));
    Field->eraseFromParent();
  }
  Next = B.CreatePtrToInt(Next, B.getInt8Ty(), "cursor.low");
  if (!Fixed)
    Next = B.CreateAnd(Next, B.getInt8(Span - 1), "within.tile");
  Limit = B.getInt8(Fixed ? Low.getConstant().getZExtValue() + Span : 0);
}

bool V6ClangLoopPointerInduction::rewriteExitCondition(
    Loop *L, PHINode *CounterIV, Value *Step,
    PHINode *PtrPhi, Value *PtrBase) {
  // Find the increment: counter.next = counter + step
  BasicBlock *Latch = L->getLoopLatch();
  Value *LatchVal = CounterIV->getIncomingValueForBlock(Latch);
  auto *CounterInc = dyn_cast<BinaryOperator>(LatchVal);
  if (!CounterInc)
    return false;

  auto *Branch = dyn_cast<BranchInst>(Latch->getTerminator());
  if (!Branch || !Branch->isConditional() || !L->isLoopExiting(Latch))
    return false;
  auto *ExitCmp = dyn_cast<ICmpInst>(Branch->getCondition());
  if (DistanceCandidates.contains(CounterIV) && CounterIV->hasOneUse()) {
    // j + step < limit iff (limit - 1 - j) >= step. Both the initial
    // bound and non-wrapping addition have been proved before rewriting.
    BasicBlock *Pre = L->getLoopPreheader();
    IRBuilder<> Init(Pre->getTerminator());
    Value *Last = Init.CreateSub(ExitCmp->getOperand(1), Init.getInt16(1));
    Value *Dist = Init.CreateSub(Last, CounterIV->getIncomingValueForBlock(Pre));
    auto *Remaining = PHINode::Create(Init.getInt16Ty(), 2, "distance", CounterIV);
    Remaining->addIncoming(Dist, Pre);
    IRBuilder<> B(Branch);
    Remaining->addIncoming(B.CreateSub(Remaining, Step), Latch);
    Branch->setCondition(B.CreateICmpUGE(Remaining, Step));
    ExitCmp->eraseFromParent();
    CounterIV->removeIncomingValue(Latch, false);
    CounterInc->eraseFromParent();
    CounterIV->eraseFromParent();
    return true;
  }
  if (!ExitCmp || !ExitCmp->isEquality() || !ExitCmp->hasOneUse() ||
      ExitCmp->getOperand(0) != CounterInc)
    return false;
  auto *ExitLimit = dyn_cast<ConstantInt>(ExitCmp->getOperand(1));
  if (!ExitLimit)
    return false;

  // Compute end-of-pointer: PtrBase + ExitLimit.
  // The pointer phi always equals Base + counter, so when counter_next ==
  // ExitLimit the pointer_next == Base + ExitLimit.  Multiplying by Step
  // would be wrong: codegen's LSR may have already folded the original
  // step-1 counter into a step-N counter (e.g. step=2, limit=16 for an
  // 8-iteration loop with stride 2), making ExitLimit the correct byte
  // offset directly.
  int64_t EndOffset = ExitLimit->getSExtValue();

  BasicBlock *Preheader = L->getLoopPreheader();
  IRBuilder<> PreBuilder(Preheader->getTerminator());
  IRBuilder<> CmpBuilder(Branch);
  Value *Next = PtrPhi->getIncomingValueForBlock(Latch);
  Value *Limit = nullptr;
  // A second, wrapping byte IV can supply the exit flag for a full page.
  // Only use a defined, unflagged increment: a poison IV must not control
  // a branch that was previously independent of it.
  auto *Start = dyn_cast<ConstantInt>(CounterIV->getIncomingValueForBlock(Preheader));
  bool UnitStride = Step == CmpBuilder.getInt16(1);
  bool ExitOnEqual =
      Branch->getSuccessor(ExitCmp->getPredicate() == ICmpInst::ICMP_EQ ? 1 : 0)
      == L->getHeader();
  unsigned Pages = ExitLimit->getZExtValue() / 256;
  bool WholePages = UnitStride && Start && Start->isZero() && Pages &&
                    EndOffset % 256 == 0 && ExitOnEqual;
  bool CanGroup = WholePages && Pages > 1 && L->getNumBlocks() == 1 &&
                  !Latch->getParent()->hasOptSize() && !Latch->getParent()->hasOptNone() &&
                  CounterIV->hasOneUse() && CounterInc->hasNUses(2) &&
                  std::distance(Latch->phis().begin(), Latch->phis().end()) == 3;
  if (WholePages && (Pages == 1 || CanGroup)) {
    for (PHINode &PN : L->getHeader()->phis()) {
      if (!PN.getType()->isIntegerTy(8) ||
          PN.getIncomingValueForBlock(Preheader) != CmpBuilder.getInt8(0))
        continue;
      auto *Inc = dyn_cast<BinaryOperator>(PN.getIncomingValueForBlock(Latch));
      // Any odd increment visits every byte exactly once before wrapping.
      if (Inc && Inc->getOpcode() == Instruction::Add &&
          Inc->getOperand(0) == &PN && isa<ConstantInt>(Inc->getOperand(1)) &&
          cast<ConstantInt>(Inc->getOperand(1))->getValue()[0] &&
          !Inc->hasNoSignedWrap() && !Inc->hasNoUnsignedWrap()) {
        Next = Inc;
        Limit = CmpBuilder.getInt8(0);
        break;
      }
    }
  }
  // An independent byte countdown is cheap for a page of byte operations,
  // but not if a word reduction or a second pointer needs the same registers.
  bool ShortOuter = !L->getSubLoops().empty() && UnitStride && Start &&
                    Start->isZero() && ExitOnEqual && EndOffset > 0 &&
                    EndOffset <= 256;
  bool ShortRow = L->getParentLoop() && L->getNumBlocks() == 1 && UnitStride &&
                  Start && Start->isZero() && ExitOnEqual && EndOffset > 1 &&
                  EndOffset < 256 && isa<PHINode>(PtrBase);
  if (!Limit && ((WholePages && Pages == 1 && L->getNumBlocks() == 1) ||
                 ShortOuter || ShortRow) && CounterIV->hasOneUse() &&
      CounterInc->hasNUses(2) && !Latch->getParent()->hasOptNone() &&
      llvm::all_of(L->getHeader()->phis(), [&](PHINode &P) {
        return &P == CounterIV || &P == PtrPhi || P.getType()->isIntegerTy(8);
      })) {
    auto *Count = PHINode::Create(CmpBuilder.getInt8Ty(), 2, "remaining",
                                  &L->getHeader()->front());
    Count->addIncoming(CmpBuilder.getInt8(EndOffset), Preheader);
    Next = CmpBuilder.CreateSub(Count, CmpBuilder.getInt8(1));
    Count->addIncoming(Next, Latch);
    Limit = CmpBuilder.getInt8(0);
  }
  if (!Limit && Start && Start->isZero() && ExitOnEqual &&
      L->getNumBlocks() == 1 && !Latch->getParent()->hasOptNone())
    if (auto *Stride = dyn_cast<ConstantInt>(Step))
      selectPageWindow(CmpBuilder, PtrPhi, PtrBase, Stride->getZExtValue(),
                       ExitLimit->getZExtValue(), Next, Limit);
  if (!Limit)
    Limit = PreBuilder.CreateGEP(PreBuilder.getInt8Ty(), PtrBase,
                                 PreBuilder.getInt16(EndOffset), "ptr.end");
  Value *NewCmp = CmpBuilder.CreateICmp(ExitCmp->getPredicate(), Next, Limit,
                                       "ptr.exit");
  ExitCmp->replaceAllUsesWith(NewCmp);
  ExitCmp->eraseFromParent();

  // The counter may still supply data, not just addresses.
  if (CounterInc->hasOneUse() && CounterIV->hasOneUse()) {
    CounterIV->removeIncomingValue(Latch, false);
    CounterInc->eraseFromParent();
    CounterIV->eraseFromParent();
  }
  if (CanGroup && Next->getType()->isIntegerTy(8)) {
    Branch->setMetadata(LLVMContext::MD_prof, nullptr);
    countGroups(Branch, Preheader, CmpBuilder.getInt8(Pages));
  }

  return true;
}

// A do-while ordered comparison executes once even for a zero bound.
// Only use a wrapping byte countdown when entry excludes that case.
static bool canCountDown(Loop *L, ScalarEvolution &SE) {
  auto *Latch = L->getLoopLatch();
  auto *Pre = L->getLoopPreheader();
  if (!Latch || !Pre || !L->isInnermost())
    return false;
  auto *Br = dyn_cast<BranchInst>(Latch->getTerminator());
  if (!Br || !Br->isConditional() || Br->getSuccessor(0) != L->getHeader() ||
      !L->isLoopExiting(Latch))
    return false;
  auto *Cmp = dyn_cast<ICmpInst>(Br->getCondition());
  if (!Cmp || !Cmp->hasOneUse() || Cmp->getPredicate() != ICmpInst::ICMP_ULT)
    return false;
  auto *Inc = dyn_cast<BinaryOperator>(Cmp->getOperand(0));
  Value *Limit = Cmp->getOperand(1);
  if (!Inc || !Inc->getType()->isIntegerTy(16) || !Inc->hasNUses(2) ||
      Inc->getOpcode() != Instruction::Add ||
      !PatternMatch::match(Inc->getOperand(1), PatternMatch::m_One()) ||
      !L->isLoopInvariant(Limit))
    return false;
  auto *IV = dyn_cast<PHINode>(Inc->getOperand(0));
  if (!IV || IV->getParent() != L->getHeader() || !IV->hasOneUse() ||
      IV->getIncomingValueForBlock(Latch) != Inc ||
      !PatternMatch::match(IV->getIncomingValueForBlock(Pre), PatternMatch::m_Zero()))
    return false;
  // A carried word and a cursor already need two pairs. Keeping the byte
  // count live alongside the next word forces a spill on every comparison.
  if (llvm::count_if(L->getHeader()->phis(), [](PHINode &PN) {
        return !PN.getType()->isIntegerTy(8);
      }) > 2)
    return false;
  const SCEV *Bound = SE.getSCEV(Limit);
  // InstCombine can turn (2^n - 1) - i into i xor (2^n - 1).
  // SCEV may then treat the whole expression as an unknown.
  bool Fits = SE.getUnsignedRangeMax(Bound).ule(256);
  if (auto *Xor = dyn_cast<BinaryOperator>(Limit))
    if (Xor->getOpcode() == Instruction::Xor)
      Fits |= SE.getUnsignedRangeMax(SE.getSCEV(Xor->getOperand(0))).ult(256) &&
              SE.getUnsignedRangeMax(SE.getSCEV(Xor->getOperand(1))).ult(256);
  return Fits &&
         SE.isLoopEntryGuardedByCond(L, ICmpInst::ICMP_NE, Bound,
                                     SE.getZero(Limit->getType()));
}

static void countDown(Loop *L) {
  auto *Latch = L->getLoopLatch();
  auto *Pre = L->getLoopPreheader();
  auto *Br = cast<BranchInst>(Latch->getTerminator());
  auto *Cmp = cast<ICmpInst>(Br->getCondition());
  auto *Inc = cast<BinaryOperator>(Cmp->getOperand(0));
  auto *IV = cast<PHINode>(Inc->getOperand(0));
  IRBuilder<> Init(Pre->getTerminator());
  IRBuilder<> B(Br);
  auto *Count = PHINode::Create(B.getInt8Ty(), 2, "remaining", IV);
  Count->addIncoming(Init.CreateTrunc(Cmp->getOperand(1), B.getInt8Ty()), Pre);
  Value *Next = B.CreateSub(Count, B.getInt8(1));
  Count->addIncoming(Next, Latch);
  Br->setCondition(B.CreateICmpNE(Next, B.getInt8(0)));
  Cmp->eraseFromParent();
  IV->removeIncomingValue(Latch, false);
  Inc->eraseFromParent();
  IV->eraseFromParent();
}

// For a bounded walk over records, (i xor mask) == mask - i when mask
// consists of low ones. Step backwards by the record size instead of
// multiplying the reversed index for each field access.
static GetElementPtrInst *findReverseField(Loop *L, ScalarEvolution &SE) {
  if (L->getNumBlocks() != 1 || !L->getLoopPreheader())
    return nullptr;
  auto *Body = L->getHeader();
  for (Instruction &I : *Body) {
    auto *GEP = dyn_cast<GetElementPtrInst>(&I);
    if (!GEP || GEP->getNumIndices() != 3 ||
        !isa<GlobalVariable>(GEP->getPointerOperand()) ||
        !PatternMatch::match(GEP->getOperand(1), PatternMatch::m_Zero()) ||
        !GEP->getResultElementType()->isIntegerTy(8))
      continue;
    auto *Array = dyn_cast<ArrayType>(GEP->getSourceElementType());
    auto *Xor = dyn_cast<BinaryOperator>(GEP->getOperand(2));
    if (!Array || !Array->getElementType()->isStructTy() || !Xor ||
        Xor->getOpcode() != Instruction::Xor || !Xor->hasOneUse() ||
        !Xor->getType()->isIntegerTy(16))
      continue;
    auto *Mask = dyn_cast<ConstantInt>(Xor->getOperand(1));
    auto *IV = dyn_cast<PHINode>(Xor->getOperand(0));
    if (!Mask || !Mask->getValue().isMask() || !IV || IV->getParent() != Body ||
        !PatternMatch::match(IV->getIncomingValueForBlock(L->getLoopPreheader()),
                             PatternMatch::m_Zero()) ||
        !PatternMatch::match(IV->getIncomingValueForBlock(Body),
                             PatternMatch::m_Add(PatternMatch::m_Specific(IV),
                                                 PatternMatch::m_One())))
      continue;
    unsigned Max = SE.getSmallConstantMaxTripCount(L);
    if (Max && Max - 1 <= Mask->getZExtValue())
      return GEP;
  }
  return nullptr;
}

static void reverseField(Loop *L, GetElementPtrInst *GEP) {
  auto *Body = L->getHeader();
  auto *Pre = L->getLoopPreheader();
  auto *Xor = cast<BinaryOperator>(GEP->getOperand(2));
  auto *Array = cast<ArrayType>(GEP->getSourceElementType());
  IRBuilder<> Init(Pre->getTerminator());
  Value *First = Init.CreateGEP(Array, GEP->getPointerOperand(),
                                {GEP->getOperand(1), Xor->getOperand(1),
                                 GEP->getOperand(3)});
  auto *Ptr = PHINode::Create(GEP->getType(), 2, "reverse.field", &Body->front());
  Ptr->addIncoming(First, Pre);
  IRBuilder<> B(Body->getTerminator());
  Ptr->addIncoming(B.CreateGEP(Array->getElementType(), Ptr, B.getInt16(-1)), Body);
  GEP->replaceAllUsesWith(Ptr);
  GEP->eraseFromParent();
  Xor->eraseFromParent();
}

struct PageAccess {
  Use *Pointer;
  PHINode *Cursor;
  unsigned Address;
};

static void collectPageOffsets(Loop *L, ScalarEvolution &SE,
                               SmallVectorImpl<PageAccess> &Pages) {
  auto *Body = L->getHeader();
  if (L->getNumBlocks() != 1 || !L->getLoopPreheader())
    return;
  const DataLayout &DL = Body->getModule()->getDataLayout();
  for (PHINode &Cursor : Body->phis()) {
    if (!Cursor.getType()->isPointerTy() || DL.isNonIntegralPointerType(Cursor.getType()) ||
        DL.getPointerTypeSizeInBits(Cursor.getType()) != 16 ||
        DL.getIndexTypeSizeInBits(Cursor.getType()) != 16)
      continue;
    SmallVector<PageAccess, 4> Fields;
    for (Instruction &Inst : *Body) {
      if (!isa<LoadInst, StoreInst>(Inst))
        continue;
      auto &Pointer = Inst.getOperandUse(isa<LoadInst>(Inst) ? 0 : 1);
      if (Pointer->getType() != Cursor.getType())
        continue;
      APInt Offset(16, 0);
      Value *Base = Pointer->stripAndAccumulateConstantOffsets(DL, Offset, true);
      if (Base == &Cursor && !Offset.isZero() && Offset.isAligned(Align(256)))
        Fields.push_back({&Pointer, &Cursor, unsigned(Offset.getZExtValue())});
    }
    if (Fields.size() < 2)
      continue;
    auto *Word = Type::getInt16Ty(Body->getContext());
    auto *Address = SE.getPtrToIntExpr(SE.getSCEVAtScope(&Cursor, L), Word);
    unsigned First = SE.getUnsignedRangeMin(Address).getZExtValue() >> 8;
    if (First != (SE.getUnsignedRangeMax(Address).getZExtValue() >> 8))
      continue;
    for (auto Field : Fields) {
      Field.Address += First << 8;
      Pages.push_back(Field);
    }
  }
}

static void materializePage(PageAccess Field) {
  IRBuilder<> Builder(cast<Instruction>(Field.Pointer->getUser()));
  auto *Low = Builder.CreatePtrToInt(Field.Cursor, Builder.getInt8Ty());
  auto *Address = Builder.CreateOr(Builder.CreateZExt(Low, Builder.getInt16Ty()),
                                   Builder.getInt16(Field.Address));
  Field.Pointer->set(Builder.CreateIntToPtr(Address, Field.Cursor->getType()));
}

bool V6ClangLoopPointerInduction::runOnFunction(Function &F) {
  if (DisableLoopPointerInduction)
    return false;

  auto &LI = getAnalysis<LoopInfoWrapperPass>().getLoopInfo();
  auto &SE = getAnalysis<ScalarEvolutionWrapperPass>().getSE();
  DistanceCandidates.clear();
  SmallVector<Loop *, 4> ShortCounts;
  SmallVector<PageAccess, 8> Pages;
  SmallVector<std::pair<Loop *, GetElementPtrInst *>, 4> ReverseFields;
  for (Loop *L : LI.getLoopsInPreorder()) {
    if (!F.hasOptNone())
      collectPageOffsets(L, SE, Pages);
    if (!F.hasOptNone() && canCountDown(L, SE))
      ShortCounts.push_back(L);
    if (!F.hasOptNone() && !F.hasOptSize())
      if (auto *Field = findReverseField(L, SE))
        ReverseFields.emplace_back(L, Field);
    if (L->getNumBlocks() != 1 || F.hasOptSize() || F.hasOptNone())
      continue;
    Value *Step;
    auto *IV = findCounterIV(L, Step);
    if (!IV || isa<ConstantInt>(Step) || !IV->hasNUses(2))
      continue;
    auto *Body = L->getHeader();
    // Only form a distance when the store and advance can be scheduled
    // ahead of the subtraction. Otherwise the two live distances spill.
    auto *Inc = cast<BinaryOperator>(IV->getIncomingValueForBlock(Body));
    auto U = IV->user_begin();
    if (*U == Inc)
      ++U;
    auto *GEP = dyn_cast<GetElementPtrInst>(*U);
    if (!GEP || !GEP->hasOneUse() || GEP->getParent() != Body)
      continue;
    auto *Store = dyn_cast<StoreInst>(*GEP->user_begin());
    if (!Store || !Store->isSimple() || !isa<ConstantInt>(Store->getValueOperand()) ||
        !Store->getValueOperand()->getType()->isIntegerTy(8))
      continue;
    auto *Br = dyn_cast<BranchInst>(Body->getTerminator());
    if (!Br || !Br->isConditional() || Br->getSuccessor(0) != Body)
      continue;
    auto *Cmp = dyn_cast<ICmpInst>(Br->getCondition());
    if (!Cmp || !Cmp->hasOneUse() || Cmp->getPredicate() != ICmpInst::ICMP_ULT ||
        Cmp->getOperand(0) != Inc || !Inc->hasNoUnsignedWrap() ||
        !Inc->hasNUses(2) || !isa<ConstantInt>(Cmp->getOperand(1)) ||
        !llvm::all_of(*Body, [&](Instruction &I) {
          return &I == IV || &I == GEP || &I == Store || &I == Inc ||
                 &I == Cmp || &I == Br || I.isDebugOrPseudoInst();
        }))
      continue;
    Value *Start = IV->getIncomingValueForBlock(L->getLoopPreheader());
    auto *Limit = cast<ConstantInt>(Cmp->getOperand(1));
    // An entry guard can test the unscaled index before computing 2*i.
    Value *Guarded = Start;
    if (auto *Shift = dyn_cast<BinaryOperator>(Start))
      if (Shift->getOpcode() == Instruction::Shl &&
          Shift->getOperand(1) == ConstantInt::get(IV->getType(), 1) &&
          !Limit->getValue()[0]) {
        Guarded = Shift->getOperand(0);
        Limit = ConstantInt::get(Limit->getContext(), Limit->getValue().lshr(1));
      }
    if (SE.isLoopEntryGuardedByCond(L, ICmpInst::ICMP_ULT, SE.getSCEV(Guarded),
                                    SE.getSCEV(Limit)))
      DistanceCandidates.insert(IV);
  }

  bool Changed = !ReverseFields.empty() || !ShortCounts.empty() || !Pages.empty();
  for (auto Field : Pages)
    materializePage(Field);
  for (auto [L, Field] : ReverseFields)
    reverseField(L, Field);
  for (Loop *L : ShortCounts)
    countDown(L);
  // Process outer streams before any inner-loop CFG changes.
  for (Loop *L : LI) {
    for (Loop *Sub : depth_first(L))
      Changed |= processLoop(Sub);
  }
  return Changed;
}

// Replace a counted loop's DCX/MOV/ORA/JNZ with DCR/JNZ on the hot path.
// The high byte counts groups, including the (possibly partial) first group.
static bool splitCountdown(Loop *L) {
  BasicBlock *Body = L->getHeader();
  if (L->getNumBlocks() != 1 || Body->getParent()->hasOptSize() ||
      Body->getParent()->hasOptNone())
    return false;
  auto *Br = dyn_cast<BranchInst>(Body->getTerminator());
  if (!Br || !Br->isConditional())
    return false;
  auto *Cmp = dyn_cast<ICmpInst>(Br->getCondition());
  if (!Cmp || !Cmp->hasOneUse() || !Cmp->isEquality() ||
      !PatternMatch::match(Cmp->getOperand(1), PatternMatch::m_Zero()))
    return false;
  unsigned ExitIndex = Cmp->getPredicate() == ICmpInst::ICMP_EQ ? 0 : 1;
  BasicBlock *Exit = Br->getSuccessor(ExitIndex);
  if (Exit == Body || Br->getSuccessor(1 - ExitIndex) != Body)
    return false;
  auto *Dec = dyn_cast<BinaryOperator>(Cmp->getOperand(0));
  if (!Dec || !Dec->getType()->isIntegerTy(16) || !Dec->hasNUses(2) ||
      Dec->getOpcode() != Instruction::Add ||
      !PatternMatch::match(Dec->getOperand(1), PatternMatch::m_AllOnes()))
    return false;
  auto *Count = dyn_cast<PHINode>(Dec->getOperand(0));
  if (!Count || Count->getParent() != Body || !Count->hasOneUse() ||
      Count->getIncomingValueForBlock(Body) != Dec)
    return false;
  // Avoid introducing a second backedge in multi-stream or arithmetic
  // loops: the extra live ranges can cost more than the saved test.
  if (llvm::count_if(Body->phis(),
                     [](PHINode &PN) { return PN.getType()->isPointerTy(); }) !=
          1 ||
      std::distance(Body->begin(), Body->getFirstNonPHI()->getIterator()) != 2)
    return false;
  BasicBlock *Pre = L->getLoopPreheader();
  Value *N = Count->getIncomingValueForBlock(Pre);
  if (auto *C = dyn_cast<ConstantInt>(N))
    if (C->getZExtValue() <= 256)
      return false;

  IRBuilder<> Init(Pre->getTerminator());
  // Both components must observe the same value even for an undef count.
  N = Init.CreateFreeze(N);
  Value *LoInit = Init.CreateTrunc(N, Init.getInt8Ty());
  Value *Groups = Init.CreateLShr(Init.CreateSub(N, Init.getInt16(1)), 8);
  Value *HiInit = Init.CreateAdd(Init.CreateTrunc(Groups, Init.getInt8Ty()),
                                 Init.getInt8(1));
  IRBuilder<> B(Br);
  auto *Lo = PHINode::Create(B.getInt8Ty(), 3, "count.lo", Count);
  Value *LoNext = B.CreateSub(Lo, B.getInt8(1));
  Br->setCondition(B.CreateICmp(Cmp->getPredicate(), LoNext, B.getInt8(0)));
  Br->setMetadata(LLVMContext::MD_prof, nullptr);
  Cmp->eraseFromParent();
  Count->removeIncomingValue(Body, false);
  Dec->eraseFromParent();
  Count->eraseFromParent();
  Lo->addIncoming(LoInit, Pre);
  Lo->addIncoming(LoNext, Body);
  countGroups(Br, Pre, HiInit);
  return true;
}

// In a pre-increment scan, an exit-only use of the previous pointer makes
// RA copy the entire pair on every trip. Recover it once in the exit.
static bool sinkPreviousPointer(Loop *L, PHINode &PN, GetElementPtrInst *Step) {
  BasicBlock *Exit = L->getExitBlock();
  if (L->getNumBlocks() != 1 || !Exit ||
      Exit->getSinglePredecessor() != L->getHeader() ||
      Step->getParent() != L->getHeader() || !PN.hasNUses(2) ||
      !llvm::any_of(Step->users(), [&](User *U) {
        auto *Load = dyn_cast<LoadInst>(U);
        return Load && Load->getParent() == L->getHeader();
      }))
    return false;
  for (Use &U : PN.uses()) {
    auto *I = cast<Instruction>(U.getUser());
    if (I == Step)
      continue;
    if (L->contains(I) || (isa<PHINode>(I) && I->getParent() == Exit))
      return false;
    auto *End = PHINode::Create(PN.getType(), 1, "scan.next", &Exit->front());
    End->addIncoming(Step, L->getHeader());
    IRBuilder<> B(Exit, Exit->getFirstInsertionPt());
    U.set(B.CreateGEP(B.getInt8Ty(), End, B.getInt16(-1)));
    return true;
  }
  return false;
}

// LSR often expresses a second stream as a large fixed displacement from
// the first. A second INX is cheaper than materializing that displacement
// every iteration. Keep small field offsets on the original pointer.
static bool simplifyPointerSteps(Loop *L) {
  auto *Header = L->getHeader();
  auto *Latch = L->getLoopLatch();
  auto *Pre = L->getLoopPreheader();
  const DataLayout &DL = Header->getModule()->getDataLayout();
  bool SingleStream = llvm::count_if(Header->phis(), [](PHINode &PN) {
    return !PN.getType()->isIntegerTy(8);
  }) == 1;
  bool Changed = false;
  for (PHINode &PN : Header->phis()) {
    if (!PN.getType()->isPointerTy() || DL.getIndexTypeSizeInBits(PN.getType()) != 16)
      continue;
    auto *Step = dyn_cast<GetElementPtrInst>(PN.getIncomingValueForBlock(Latch));
    APInt Stride(16, 0);
    if (!Step || Step->getPointerOperand() != &PN ||
        !Step->accumulateConstantOffset(DL, Stride) || Stride.isZero())
      continue;
    for (Instruction &I : make_early_inc_range(*Header)) {
      auto *GEP = dyn_cast<GetElementPtrInst>(&I);
      APInt Offset(16, 0);
      if (!GEP || GEP == Step || GEP->getPointerOperand() != &PN ||
          !GEP->accumulateConstantOffset(DL, Offset) || Offset != Stride)
        continue;
      // The adjacent load and the latch increment may use different
      // element types. Share a plain byte GEP without inheriting poison
      // from a stronger inbounds promise on either address.
      IRBuilder<> B(Header, Header->getFirstInsertionPt());
      Value *Next = B.CreateGEP(B.getInt8Ty(), &PN, B.getInt16(Stride.getZExtValue()),
                                "adjacent");
      Step->replaceAllUsesWith(Next);
      GEP->replaceAllUsesWith(Next);
      Step->eraseFromParent();
      GEP->eraseFromParent();
      Step = cast<GetElementPtrInst>(Next);
      Changed = true;
      break;
    }
    if (Stride.isOne() && sinkPreviousPointer(L, PN, Step))
      return true;
    // Compare the two current cursors after the backwards step, not
    // the next cursor and a saved copy of its predecessor.
    if (Stride.isAllOnes() && Header == Latch && Step->hasOneUse() &&
        llvm::any_of(PN.users(), [](User *U) { return isa<ICmpInst>(U); }) &&
        llvm::any_of(PN.users(), [](User *U) { return isa<StoreInst>(U); })) {
      IRBuilder<> Init(Pre->getTerminator());
      Value *Start = Init.CreateGEP(Init.getInt8Ty(), PN.getIncomingValueForBlock(Pre),
                                    Init.getInt16(1));
      IRBuilder<> B(Header, Header->getFirstInsertionPt());
      auto *Prev = PHINode::Create(PN.getType(), 2, "backward", &PN);
      Prev->addIncoming(Start, Pre);
      Value *Current = B.CreateGEP(B.getInt8Ty(), Prev, B.getInt16(-1));
      Prev->addIncoming(Current, Latch);
      PN.replaceAllUsesWith(Current);
      PN.eraseFromParent();
      Step->eraseFromParent();
      return true;
    }
    if (!SingleStream || !Stride.isOne())
      continue;
    for (User *U : PN.users()) {
      auto *GEP = dyn_cast<GetElementPtrInst>(U);
      APInt Offset(16, 0);
      if (!GEP || !L->contains(GEP) || !GEP->hasOneUse() ||
          !GEP->accumulateConstantOffset(DL, Offset) ||
          Offset.abs().ult(8))
        continue;
      User *Use = *GEP->user_begin();
      if (!isa<LoadInst>(Use) &&
          !(isa<StoreInst>(Use) && cast<StoreInst>(Use)->getPointerOperand() == GEP))
        continue;
      IRBuilder<> Init(Pre->getTerminator());
      IRBuilder<> B(Latch->getTerminator());
      auto *Other = PHINode::Create(PN.getType(), 2, "related", &PN);
      Other->addIncoming(Init.CreateGEP(B.getInt8Ty(), PN.getIncomingValueForBlock(Pre),
                                        Init.getInt16(Offset.getZExtValue())), Pre);
      Other->addIncoming(B.CreateGEP(B.getInt8Ty(), Other, B.getInt16(1)), Latch);
      GEP->replaceAllUsesWith(Other);
      GEP->eraseFromParent();
      return true;
    }
  }
  return Changed;
}

// A sentinel scan may keep an index solely to return its final value.
// Fold a constant displacement into the initial pointer and recover the
// length on the exit edge, not on every iteration.
static bool convertLengthScan(Loop *L, PHINode *IV, GetElementPtrInst *Addr) {
  auto *Body = L->getHeader();
  auto *Pre = L->getLoopPreheader();
  auto *Exit = L->getExitBlock();
  if (L->getNumBlocks() != 1 || !Exit || !IV->hasNUses(2) ||
      !Addr->hasOneUse() || !Addr->getResultElementType()->isIntegerTy(8) ||
      !isa<GlobalVariable>(Addr->getPointerOperand()) ||
      !PatternMatch::match(IV->getIncomingValueForBlock(Pre), PatternMatch::m_AllOnes()))
    return false;
  auto *Inc = cast<BinaryOperator>(IV->getIncomingValueForBlock(Body));
  if (!Inc->hasNUses(2))
    return false;
  PHINode *Result = nullptr;
  for (User *U : Inc->users())
    if (U != IV)
      Result = dyn_cast<PHINode>(U);
  if (!Result || Result->getParent() != Exit || Result->getNumIncomingValues() != 1)
    return false;
  auto *Field = dyn_cast<GetElementPtrInst>(*Addr->user_begin());
  APInt Offset(16, 0);
  const DataLayout &DL = Body->getModule()->getDataLayout();
  if (!Field || Field->getParent() != Body || !Field->hasOneUse() ||
      Field->getPointerOperand() != Addr || !isa<LoadInst>(*Field->user_begin()) ||
      DL.getPointerTypeSizeInBits(Addr->getType()) != 16 ||
      DL.getIndexTypeSizeInBits(Addr->getType()) != 16 ||
      DL.isNonIntegralPointerType(Addr->getType()) ||
      !Field->accumulateConstantOffset(DL, Offset))
    return false;

  IRBuilder<> Init(Pre->getTerminator());
  Value *Start = Init.CreateGEP(Init.getInt8Ty(), Addr->getPointerOperand(),
                                Init.getInt16(Offset.getZExtValue() - 1));
  IRBuilder<> B(Body->getTerminator());
  auto *Ptr = PHINode::Create(Addr->getType(), 2, "scan", IV);
  Ptr->addIncoming(Start, Pre);
  Ptr->addIncoming(B.CreateGEP(B.getInt8Ty(), Ptr, B.getInt16(1)), Body);
  Field->replaceAllUsesWith(Ptr);
  Field->eraseFromParent();
  Addr->eraseFromParent();
  auto *End = PHINode::Create(Ptr->getType(), 1, "scan.end", Result);
  End->addIncoming(Ptr->getIncomingValueForBlock(Body), Body);
  IRBuilder<> Out(Exit, Exit->getFirstInsertionPt());
  Value *AfterFirst = Init.CreateGEP(Init.getInt8Ty(), Start, Init.getInt16(1));
  Result->replaceAllUsesWith(Out.CreateSub(Out.CreatePtrToInt(End, IV->getType()),
                                           Out.CreatePtrToInt(AfterFirst, IV->getType())));
  Result->eraseFromParent();
  IV->removeIncomingValue(Body, false);
  Inc->eraseFromParent();
  IV->eraseFromParent();
  return true;
}

static bool narrowMaskedState(Loop *L) {
  auto *Header = L->getHeader();
  auto *Latch = L->getLoopLatch();
  if (Header == Latch || Header->getParent()->hasOptNone())
    return false;
  for (PHINode &State : Header->phis()) {
    if (!State.getType()->isIntegerTy(16) || State.getNumIncomingValues() != 2)
      continue;
    auto *Join = dyn_cast<PHINode>(State.getIncomingValueForBlock(Latch));
    if (!Join || Join->getParent() != Latch || !Join->hasOneUse() ||
      Join->getNumIncomingValues() != 2 ||
      Join->getIncomingBlock(0) == Join->getIncomingBlock(1) ||
        !llvm::all_of(Join->incoming_values(), [](Value *Input) {
          return !isa<InvokeInst, CallBrInst>(Input);
        }))
      continue;
    IRBuilder<> Init(L->getLoopPreheader()->getTerminator());
    auto *Byte = Init.getInt8Ty();
    if (!llvm::all_of(State.users(), [&](User *Use) {
             if (isa<TruncInst>(Use))
               return Use->getType() == Byte;
             auto *Op = dyn_cast<BinaryOperator>(Use);
             return Op && Op->getOpcode() == Instruction::And &&
               isa<ConstantInt>(Op->getOperand(1)) &&
               cast<ConstantInt>(Op->getOperand(1))->getValue().isIntN(8);
        }))
      continue;
    auto *Small = PHINode::Create(Byte, 2, "byte.state", &State);
    auto *Merged = PHINode::Create(Byte, Join->getNumIncomingValues(), "byte.next", Join);
    Small->addIncoming(Init.CreateTrunc(State.getIncomingValueForBlock(L->getLoopPreheader()), Byte),
                       L->getLoopPreheader());
    Small->addIncoming(Merged, Latch);
    for (unsigned Idx = 0; Idx != Join->getNumIncomingValues(); ++Idx) {
      auto *Pred = Join->getIncomingBlock(Idx);
      IRBuilder<> Builder(Pred->getTerminator());
      Merged->addIncoming(Builder.CreateTrunc(Join->getIncomingValue(Idx), Byte), Pred);
    }
    IRBuilder<> Builder(Header, Header->getFirstInsertionPt());
    for (User *Use : make_early_inc_range(State.users())) {
      auto *Mask = dyn_cast<BinaryOperator>(Use);
      if (!Mask)
        continue;
      for (User *Consumer : make_early_inc_range(Mask->users())) {
        if (auto *Cmp = dyn_cast<ICmpInst>(Consumer)) {
          if (Cmp->isEquality() && Cmp->getOperand(1) == Builder.getInt16(0)) {
            IRBuilder<> Test(Cmp);
            auto *Bits = Test.CreateAnd(Small, Test.CreateTrunc(Mask->getOperand(1), Byte));
            Cmp->replaceAllUsesWith(Test.CreateICmp(Cmp->getPredicate(), Bits, Test.getInt8(0)));
            Cmp->eraseFromParent();
          }
          continue;
        }
        auto *Shift = dyn_cast<BinaryOperator>(Consumer);
        if (!Shift || Mask->getOperand(1) != Builder.getInt16(255) ||
            Shift->getOpcode() != Instruction::LShr ||
            Shift->getOperand(1) != Builder.getInt16(7) || !Shift->hasOneUse())
          continue;
        auto *Result = dyn_cast<TruncInst>(*Shift->user_begin());
        if (!Result || Result->getType() != Byte)
          continue;
        IRBuilder<> Extract(Result);
        Result->replaceAllUsesWith(Extract.CreateLShr(Small, 7));
        Result->eraseFromParent();
        Shift->eraseFromParent();
      }
    }
    State.replaceAllUsesWith(Builder.CreateZExt(Small, State.getType()));
    State.eraseFromParent();
    Join->eraseFromParent();
    return true;
  }
  return false;
}

static bool reverseUnusedIndex(Loop *L) {
  auto *Body = L->getHeader();
  auto *Br = dyn_cast<BranchInst>(Body->getTerminator());
  if (L->getNumBlocks() != 1 || !Br || !Br->isConditional() ||
      Br->getSuccessor(0) != Body || Br->getSuccessor(1) == Body ||
      Body->getParent()->hasOptNone() || Body->getParent()->hasOptSize() ||
      std::distance(Body->phis().begin(), Body->phis().end()) < 3 ||
      !llvm::any_of(Body->phis(), [](PHINode &PN) { return PN.getType()->isPointerTy(); }))
    return false;
  auto *Cmp = dyn_cast<ICmpInst>(Br->getCondition());
  if (!Cmp || !Cmp->hasOneUse() || Cmp->getPredicate() != ICmpInst::ICMP_ULT)
    return false;
  Value *Limit = Cmp->getOperand(1);
  auto *Next = dyn_cast<BinaryOperator>(Cmp->getOperand(0));
  if (!Next || isa<Constant>(Limit) || !Limit->getType()->isIntegerTy(16) ||
      !L->isLoopInvariant(Limit) ||
      Next->getOpcode() != Instruction::Add || !Next->hasNUses(2) ||
      !PatternMatch::match(Next->getOperand(1), PatternMatch::m_One()))
    return false;
  auto *Index = dyn_cast<PHINode>(Next->getOperand(0));
  auto *Pre = L->getLoopPreheader();
  if (!Index || Index->getParent() != Body || !Index->hasOneUse() ||
      Index->getIncomingValueForBlock(Body) != Next ||
      !PatternMatch::match(Index->getIncomingValueForBlock(Pre), PatternMatch::m_Zero()))
    return false;
  IRBuilder<> Init(Pre->getTerminator());
  Index->setIncomingValueForBlock(Pre, Init.CreateBinaryIntrinsic(
      Intrinsic::umax, Init.CreateFreeze(Limit), Init.getInt16(1)));
  Next->dropPoisonGeneratingFlags();
  Next->setOperand(1, Init.getInt16(-1));
  Cmp->setPredicate(ICmpInst::ICMP_NE);
  Cmp->setOperand(1, Init.getInt16(0));
  return true;
}

bool V6ClangLoopPointerInduction::processLoop(Loop *L) {

  if (!L->getLoopPreheader() || !L->getLoopLatch())
    return false;
  if (splitCountdown(L))
    return true;
  bool Changed = narrowMaskedState(L);
  if (L->isInnermost() && !L->getHeader()->getParent()->hasOptNone())
    Changed |= simplifyPointerSteps(L);

  Value *Step;
  PHINode *CounterIV = findCounterIV(L, Step);
  if (!CounterIV)
    return reverseUnusedIndex(L) || Changed;

  // In an outer loop a new pointer competes with all inner live ranges.
  // Require one address-only index and no other word-sized recurrence.
  if (!L->getSubLoops().empty() &&
      (!CounterIV->hasNUses(2) || Step != ConstantInt::get(CounterIV->getType(), 1) ||
       !llvm::all_of(L->getHeader()->phis(), [&](PHINode &PN) {
         return &PN == CounterIV || PN.getType()->isIntegerTy(8);
       })))
    return false;

  // Collect GEPs in the loop that use the counter IV.
  SmallVector<GetElementPtrInst *, 4> GEPs;
  for (BasicBlock *BB : L->blocks()) {
    for (Instruction &I : *BB) {
      if (auto *GEP = dyn_cast<GetElementPtrInst>(&I)) {
        // Match 1-index or 2-index GEPs with the counter as the last index.
        Value *LastIdx = GEP->getOperand(GEP->getNumOperands() - 1);
        if (LastIdx != CounterIV)
          continue;
        if (!L->isLoopInvariant(GEP->getPointerOperand()))
          continue;
        if (GEP->getNumIndices() == 1) {
          GEPs.push_back(GEP);
        } else if (GEP->getNumIndices() == 2) {
          auto *FirstIdx = dyn_cast<ConstantInt>(GEP->getOperand(1));
          if (FirstIdx && FirstIdx->isZero())
            GEPs.push_back(GEP);
        }
      }
    }
  }

  if (GEPs.empty())
    return reverseUnusedIndex(L) || Changed;
  if (!L->getSubLoops().empty() && GEPs.front()->getParent() != L->getHeader())
    return false;

  if (GEPs.size() == 1 && Step == ConstantInt::get(CounterIV->getType(), 1) &&
      convertLengthScan(L, CounterIV, GEPs.front()))
    return true;

  PHINode *FirstPtrPhi = nullptr;
  Value *FirstPtrBase = nullptr;

  for (GetElementPtrInst *GEP : GEPs) {
    Value *Base = GEP->getPointerOperand();
    // LSR may rematerialize the same byte address in a conditional block.
    // The header pointer dominates both uses; don't allocate a second pair.
    if (FirstPtrPhi && Base == FirstPtrBase &&
        GEP->getResultElementType()->isIntegerTy(8)) {
      GEP->replaceAllUsesWith(FirstPtrPhi);
      GEP->eraseFromParent();
      continue;
    }
    PHINode *CreatedPhi = nullptr;
    if (convertGEP(L, CounterIV, Step, GEP, CreatedPhi)) {
      Changed = true;
      if (!FirstPtrPhi) {
        FirstPtrPhi = CreatedPhi;
        FirstPtrBase = Base;
      }
    }
  }

  // Try to eliminate the counter IV by rewriting the exit condition.
  if (Changed && FirstPtrPhi &&
      rewriteExitCondition(L, CounterIV, Step, FirstPtrPhi, FirstPtrBase))
    return true;

  return reverseUnusedIndex(L) || Changed;
}

FunctionPass *llvm::createV6ClangLoopPointerInductionPass() {
  return new V6ClangLoopPointerInduction();
}
