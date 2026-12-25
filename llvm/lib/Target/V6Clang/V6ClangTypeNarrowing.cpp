//===-- V6ClangTypeNarrowing.cpp - Narrow i16 to i8 where safe ---------------===//
//
// Part of the V6CLANG backend for LLVM.
//
// IR-level FunctionPass that narrows provably-bounded i16 computations to i8.
// On the 8080, i8 operations are 2-4x cheaper than their i16 equivalents
// (which expand to multi-instruction sequences through the accumulator).
//
// This pass analyzes:
//
// 1. Loop induction variables: If a loop counter is initialized from a
//    constant < 256 and only incremented/decremented by 1 (or small constant),
//    and the exit condition is < 256, narrow the IV to i8.
//
// 2. Truncated results: If an i16 value is computed but only the low byte
//    is ever used (via trunc, and 0xFF, or store to i8), narrow the
//    computation.
//
// 3. Zero-extended i8: If an i16 value is produced by zext from i8 and
//    only used in operations that are valid for i8, remove the extension.
//
// Toggle: -v6clang-disable-type-narrowing
//
//===----------------------------------------------------------------------===//

#include "V6Clang.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/Pass.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/KnownBits.h"
#include <tuple>

using namespace llvm;
using namespace PatternMatch;

#define DEBUG_TYPE "v6clang-type-narrowing"

static cl::opt<bool> DisableTypeNarrowing(
    "v6clang-disable-type-narrowing",
    cl::desc("Disable V6CLANG i16-to-i8 type narrowing"),
    cl::init(false), cl::Hidden);

namespace {

class V6ClangTypeNarrowing : public FunctionPass {
public:
  static char ID;
  V6ClangTypeNarrowing() : FunctionPass(ID) {}

  StringRef getPassName() const override {
    return "V6CLANG Type Narrowing";
  }

  bool runOnFunction(Function &F) override;

  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.addRequired<ScalarEvolutionWrapperPass>();
    AU.setPreservesCFG();
  }

private:
  /// Try to narrow a zext i8 -> i16 that feeds only operations valid at i8.
  bool tryNarrowZext(ZExtInst *ZExt);

  /// Check if all users of V can work with i8 instead of i16.
  bool allUsersNarrowable(Value *V, Type *NarrowTy);

  /// Return true when every user of V is `icmp eq/ne V, 0`.
  /// Used to relax the PHI sibling guard: if the AND result is consumed only
  /// by a flag check, no register is allocated for it and the register-
  /// pressure argument does not apply.
  bool allUsersAreZeroTests(Value *V);

  /// Narrow `(and i16 x, C)` where C < 256 to `zext(and i8 (trunc x), C)`.
  /// Since C's high byte is zero the result is identical, and ANI is far
  /// cheaper than V6CLANG_AND16 (2 insns vs 6).
  bool tryNarrowAndConst(BinaryOperator *And);

  /// Try to narrow an i16 loop induction PHI to i8 when its range provably
  /// fits in 8 bits (constant start in [0,255], step ±1, exit on equality
  /// with a constant that fits in i8, including via inttoptr+icmp-null).
  bool tryNarrowLoopIV(PHINode *PN, bool BoundedStore);
};

} // end anonymous namespace

char V6ClangTypeNarrowing::ID = 0;

/// Check if all users of an i16 value only use the low 8 bits.
bool V6ClangTypeNarrowing::allUsersNarrowable(Value *V, Type *NarrowTy) {
  for (User *U : V->users()) {
    if (auto *Trunc = dyn_cast<TruncInst>(U)) {
      if (Trunc->getType() == NarrowTy)
        continue; // trunc to i8 — perfect.
      return false;
    }

    if (auto *Store = dyn_cast<StoreInst>(U)) {
      // Storing an i16 to an i8 location. Actually, this wouldn't type-check
      // in LLVM IR. If it's storing the full i16, we can't narrow.
      (void)Store;
      return false;
    }

    if (auto *ICmp = dyn_cast<ICmpInst>(U)) {
      // If comparing against a constant that fits in i8, narrowable.
      Value *Other = ICmp->getOperand(0) == V ? ICmp->getOperand(1)
                                               : ICmp->getOperand(0);
      if (auto *CI = dyn_cast<ConstantInt>(Other)) {
        if (CI->getValue().getActiveBits() <= 8)
          continue;
      }
      return false;
    }

    if (auto *BO = dyn_cast<BinaryOperator>(U)) {
      // add, sub, and, or, xor with small constants or other narrow values.
      // For safety, only allow if the result is also only used narrowly.
      // This could recurse, but limit depth to avoid complexity.
      (void)BO;
      return false;
    }

    if (auto *PHI = dyn_cast<PHINode>(U)) {
      // PHI nodes complicate narrowing — skip for now.
      (void)PHI;
      return false;
    }

    // Any other use prevents narrowing.
    return false;
  }
  return true;
}

bool V6ClangTypeNarrowing::tryNarrowZext(ZExtInst *ZExt) {
  if (!ZExt->getSrcTy()->isIntegerTy(8) || !ZExt->getDestTy()->isIntegerTy(16))
    return false;

  // Check if all users can work with the original i8 value.
  Type *I8Ty = ZExt->getSrcTy();
  if (!allUsersNarrowable(ZExt, I8Ty))
    return false;

  // Replace uses: for uses that are trunc i16 -> i8, replace with the
  // original i8 source directly.
  Value *Src = ZExt->getOperand(0);
  SmallVector<Instruction *, 4> ToErase;

  for (User *U : llvm::make_early_inc_range(ZExt->users())) {
    if (auto *Trunc = dyn_cast<TruncInst>(U)) {
      if (Trunc->getType() == I8Ty) {
        Trunc->replaceAllUsesWith(Src);
        ToErase.push_back(Trunc);
      }
    } else if (auto *ICmp = dyn_cast<ICmpInst>(U)) {
      // Narrow the comparison: replace the i16 compare with i8.
      IRBuilder<> Builder(ICmp);
      Value *Other = ICmp->getOperand(0) == ZExt ? ICmp->getOperand(1)
                                                  : ICmp->getOperand(0);
      Value *NarrowOther = Builder.CreateTrunc(Other, I8Ty);
      Value *NewCmp;
      if (ICmp->getOperand(0) == ZExt)
        NewCmp = Builder.CreateICmp(ICmp->getPredicate(), Src, NarrowOther);
      else
        NewCmp = Builder.CreateICmp(ICmp->getPredicate(), NarrowOther, Src);
      ICmp->replaceAllUsesWith(NewCmp);
      ToErase.push_back(ICmp);
    }
  }

  for (Instruction *I : ToErase)
    I->eraseFromParent();

  // If the zext has no remaining users, remove it.
  if (ZExt->use_empty()) {
    ZExt->eraseFromParent();
    return true;
  }

  return !ToErase.empty();
}

bool V6ClangTypeNarrowing::allUsersAreZeroTests(Value *V) {
  if (V->use_empty())
    return false;
  for (User *U : V->users()) {
    auto *ICmp = dyn_cast<ICmpInst>(U);
    if (!ICmp || !ICmp->isEquality())
      return false;
    Value *Other = ICmp->getOperand(0) == V ? ICmp->getOperand(1)
                                            : ICmp->getOperand(0);
    if (!match(Other, m_Zero()))
      return false;
  }
  return true;
}

bool V6ClangTypeNarrowing::tryNarrowAndConst(BinaryOperator *And) {
  if (!And->getType()->isIntegerTy(16))
    return false;
  assert(And->getOpcode() == Instruction::And);

  // Pick out the constant operand.
  ConstantInt *C = dyn_cast<ConstantInt>(And->getOperand(1));
  Value *X = And->getOperand(0);
  if (!C) {
    C = dyn_cast<ConstantInt>(And->getOperand(0));
    X = And->getOperand(1);
  }
  if (!C)
    return false;

  // C must fit in 8 bits (high byte == 0). getActiveBits()==0 means C==0,
  // which is also fine (result is always zero).
  if (C->getValue().getActiveBits() > 8)
    return false;

  // Skip if every user is a trunc — DAGCombiner already folds
  // (trunc (and i16 x, C_small)) -> (ANI C) for free. Inserting an explicit
  // trunc here would create an extra live range that increases register
  // pressure and disrupts the spill/reload schedule (see: lfsr16 regression).
  bool allTrunc = true;
  for (User *U : And->users()) {
    if (!isa<TruncInst>(U)) {
      allTrunc = false;
      break;
    }
  }
  if (allTrunc)
    return false;

  // Skip if X is a PHI that shares its loop header with other i16 PHI nodes.
  // Multiple concurrent i16 loop variables imply high register pressure; the
  // `trunc i16 X to i8` we would add creates a competing live range that the
  // RA resolves with extra spill/reload pairs, hurting performance.
  // NOTE: tryNarrowLoopIV must run BEFORE this pass so that small-range
  // loop counters (e.g. k < 8) are already narrowed to i8 and do not
  // artificially inflate the sibling count (see: fib_crc vs lfsr16).
  //
  // Exception: if ALL users of the AND result are zero-tests (icmp eq/ne
  // with 0), the narrowed result is consumed only by a flag check — ANI sets
  // the Z flag directly — so no register is ever allocated for it.  The
  // register-pressure argument does not apply and the guard can be skipped.
  if (auto *PN = dyn_cast<PHINode>(X)) {
    if (!allUsersAreZeroTests(And)) {
      BasicBlock *Header = PN->getParent();
      for (PHINode &Sibling : Header->phis()) {
        if (&Sibling == PN)
          continue;
        if (Sibling.getType()->isIntegerTy(16))
          return false;
      }
    }
  }

  // Rewrite: (and i16 x, C) -> zext(and i8 (trunc x), (i8)C)
  // Correctness: high_byte(C)==0 => high_byte(result)==0 always.
  IRBuilder<> B(And);
  Type *I8Ty = Type::getInt8Ty(And->getContext());
  Value *Lo = B.CreateTrunc(X, I8Ty, X->getName() + ".lo");
  Value *AndI8 = B.CreateAnd(Lo, ConstantInt::get(I8Ty, C->getZExtValue()),
                             And->getName() + ".narrow");
  Value *ZExt = B.CreateZExt(AndI8, And->getType(), And->getName() + ".zext");
  And->replaceAllUsesWith(ZExt);
  And->eraseFromParent();
  return true;
}

// LSR sometimes widens a wrapping byte recurrence to a word and masks
// both the loop input and its result. Only the low byte crosses the latch.
static bool narrowMaskedRecurrence(PHINode *PN) {
  if (PN->getNumIncomingValues() != 2 || !PN->hasOneUse())
    return false;
  unsigned Start = isa<ConstantInt>(PN->getIncomingValue(0)) ? 0 : 1;
  auto *Init = dyn_cast<ConstantInt>(PN->getIncomingValue(Start));
  auto *Update = dyn_cast<BinaryOperator>(PN->getIncomingValue(1 - Start));
  ConstantInt *Scale, *Bias;
  if (!Init || !Update || !Update->hasNUses(2) ||
      !match(Update, m_Add(m_Mul(m_And(m_Specific(PN), m_SpecificInt(255)),
                                m_ConstantInt(Scale)), m_ConstantInt(Bias))))
    return false;
  auto *Mul = cast<BinaryOperator>(Update->getOperand(0));
  auto *Mask = cast<BinaryOperator>(Mul->getOperand(0));
  if (!Mul->hasOneUse() || !Mask->hasOneUse())
    return false;
  auto U = Update->user_begin();
  if (*U == PN)
    ++U;
  auto *Result = dyn_cast<BinaryOperator>(*U);
  if (!Result || !match(Result, m_And(m_Specific(Update), m_SpecificInt(255))))
    return false;

  IRBuilder<> B(Update);
  auto *Byte = PHINode::Create(B.getInt8Ty(), 2, "byte.iv", PN);
  Byte->addIncoming(B.CreateTrunc(Init, B.getInt8Ty()), PN->getIncomingBlock(Start));
  Value *Next = B.CreateAdd(B.CreateMul(Byte, B.CreateTrunc(Scale, B.getInt8Ty())),
                            B.CreateTrunc(Bias, B.getInt8Ty()));
  Byte->addIncoming(Next, PN->getIncomingBlock(1 - Start));
  for (User *Use : make_early_inc_range(Result->users())) {
    auto *Cmp = dyn_cast<ICmpInst>(Use);
    if (Cmp && Cmp->isEquality() && match(Cmp->getOperand(1), m_Zero())) {
      Cmp->setOperand(0, Next);
      Cmp->setOperand(1, B.getInt8(0));
    }
  }
  Result->replaceAllUsesWith(B.CreateZExt(Next, PN->getType()));
  Result->eraseFromParent();
  PN->removeIncomingValue(1 - Start, false);
  Update->eraseFromParent();
  Mul->eraseFromParent();
  Mask->eraseFromParent();
  PN->eraseFromParent();
  return true;
}

// LSR can split a byte index into a countdown and a second word-sized
// recurrence starting at -1, distributing the increment into its users.
// Recover the original index in register-bound arithmetic loops.
static bool mergeCounters(BasicBlock &BB) {
  auto *Br = dyn_cast<BranchInst>(BB.getTerminator());
  if (!Br || !Br->isConditional() || Br->getSuccessor(0) == Br->getSuccessor(1) ||
      llvm::any_of(BB, [](Instruction &I) { return I.mayReadOrWriteMemory(); }))
    return false;
  auto *Cmp = dyn_cast<ICmpInst>(Br->getCondition());
  if (!Cmp || !Cmp->isEquality() || !Cmp->hasOneUse() ||
      Br->getSuccessor(Cmp->getPredicate() == ICmpInst::ICMP_EQ ? 1 : 0) != &BB ||
      !match(Cmp->getOperand(1), m_Zero()))
    return false;
  auto *Dec = dyn_cast<BinaryOperator>(Cmp->getOperand(0));
  if (!Dec || Dec->getParent() != &BB || !Dec->getType()->isIntegerTy(8) ||
      !Dec->hasNUses(2) || !isa<PHINode>(Dec->getOperand(0)) ||
      !match(Dec, m_Add(m_Value(), m_AllOnes())))
    return false;
  auto *Count = cast<PHINode>(Dec->getOperand(0));
  if (Count->getParent() != &BB || Count->getNumIncomingValues() != 2 ||
      !Count->hasOneUse() || Count->getIncomingValueForBlock(&BB) != Dec)
    return false;
  BasicBlock *Pre = Count->getIncomingBlock(Count->getIncomingBlock(0) == &BB ? 1 : 0);
  auto *Limit = dyn_cast<ConstantInt>(Count->getIncomingValueForBlock(Pre));
  if (!Limit || Limit->isZero())
    return false;
  for (PHINode &Word : BB.phis()) {
    if (!Word.getType()->isIntegerTy(16) ||
        !match(Word.getIncomingValueForBlock(Pre), m_AllOnes()))
      continue;
    auto *Inc = dyn_cast<BinaryOperator>(Word.getIncomingValueForBlock(&BB));
    if (!Inc || Inc->getParent() != &BB ||
        !match(Inc, m_Add(m_Specific(&Word), m_One())))
      continue;
    IRBuilder<> B(BB.getFirstNonPHI());
    Count->setIncomingValueForBlock(Pre, B.getInt8(0));
    Value *Index = B.CreateZExt(Count, Word.getType());
    Value *Previous = B.CreateSub(Index, B.getInt16(1));
    Inc->replaceAllUsesWith(Index);
    Inc->eraseFromParent();
    Word.replaceAllUsesWith(Previous);
    Word.eraseFromParent();
    Dec->dropPoisonGeneratingFlags();
    Dec->setOperand(1, B.getInt8(1));
    Cmp->setOperand(1, Limit);
    // Share reassociated wrapping sums, e.g. a+(b+c) and (a+b)+c.
    // Only the earlier, unflagged expression may replace the later one.
    DenseMap<std::tuple<Value *, Value *, Value *>, Value *> Sums;
    DenseMap<Value *, Value *> Indexed;
    auto Reuse = [&](BasicBlock &Block) {
      for (Instruction &I : make_early_inc_range(Block)) {
        if (I.getOpcode() != Instruction::Add || !I.getType()->isIntegerTy(16) ||
            I.hasNoUnsignedWrap() || I.hasNoSignedWrap())
          continue;
        Value *Other = nullptr;
        if (match(&I, m_c_Add(m_Specific(Index), m_Value(Other)))) {
          auto [It, New] = Indexed.try_emplace(Other, &I);
          if (!New) {
            I.replaceAllUsesWith(It->second);
            I.eraseFromParent();
          }
          continue;
        }
        if (match(&I, m_Add(m_c_Add(m_Specific(Previous), m_Value(Other)), m_One()))) {
          I.setOperand(0, Other);
          I.setOperand(1, Index);
          Indexed.try_emplace(Other, &I);
          continue;
        }
        for (unsigned N : {0u, 1u}) {
          auto *Inner = dyn_cast<BinaryOperator>(I.getOperand(N));
          if (!Inner || Inner->getOpcode() != Instruction::Add ||
              Inner->hasNoUnsignedWrap() || Inner->hasNoSignedWrap())
            continue;
          SmallVector<Value *, 3> Key{Inner->getOperand(0), Inner->getOperand(1),
                                      I.getOperand(1 - N)};
          llvm::sort(Key, std::less<Value *>());
          auto [It, New] = Sums.try_emplace(std::make_tuple(Key[0], Key[1], Key[2]), &I);
          if (!New && It->second != &I) {
            I.replaceAllUsesWith(It->second);
            I.eraseFromParent();
          }
          break;
        }
      }
    };
    Reuse(BB);
    auto *Exit = Br->getSuccessor(Br->getSuccessor(0) == &BB ? 1 : 0);
    if (Exit->getSinglePredecessor() == &BB)
      Reuse(*Exit);
    for (Instruction &I : make_early_inc_range(llvm::reverse(BB)))
      if (I.use_empty() && (I.getOpcode() == Instruction::Add || &I == Previous))
        I.eraseFromParent();
    return true;
  }
  return false;
}

static bool isSmallDivisor(Value *V, const DataLayout &DL) {
  if (auto *Ext = dyn_cast<ZExtInst>(V))
    V = Ext->getOperand(0);
  ConstantRange Range = computeConstantRange(V, false);
  if (!Range.contains(APInt::getZero(Range.getBitWidth())) &&
      Range.getUnsignedMax().ule(128))
    return true;
  Value *Base;
  if (V->getType()->getIntegerBitWidth() >= 8 &&
      match(V, m_Add(m_Value(Base), m_One())) &&
      computeKnownBits(Base, DL).getMaxValue().ult(128))
    return true;

  // The biased period starts in [1,M] and either increments or resets
  // to one at M. Generic range analysis widens this cyclic PHI to full.
  auto *Phi = dyn_cast<PHINode>(V);
  if (!Phi || !Phi->getType()->isIntegerTy(8) ||
      Phi->getNumIncomingValues() != 2)
    return false;
  unsigned Init = isa<ConstantInt>(Phi->getIncomingValue(0)) ? 0 : 1;
  auto *Start = dyn_cast<ConstantInt>(Phi->getIncomingValue(Init));
  ConstantInt *Limit;
  ICmpInst::Predicate Pred;
  return Start && !Start->isZero() &&
         match(Phi->getIncomingValue(1 - Init),
               m_Select(m_ICmp(Pred, m_Specific(Phi), m_ConstantInt(Limit)),
                        m_One(), m_Add(m_Specific(Phi), m_One()))) &&
         Pred == ICmpInst::ICMP_EQ && Limit->getZExtValue() <= 128 &&
         Start->getZExtValue() <= Limit->getZExtValue();
}

static bool narrowDivisor(BinaryOperator &Div) {
  if (Div.getOpcode() != Instruction::UDiv || !Div.getType()->isIntegerTy(16))
    return false;
  Value *N = Div.getOperand(0), *D = Div.getOperand(1);
  if (isa<Constant>(D) || !isSmallDivisor(D, Div.getModule()->getDataLayout()))
    return false;
  for (User *U : N->users())
    if (match(U, m_URem(m_Specific(N), m_Specific(D))))
      return false;
  auto *Helper = Div.getModule()->getFunction("__v6clang_udiv_small");
  Type *Ty = Div.getType();
  if (!Helper || !Helper->hasFnAttribute("v6clang-rt-helper") ||
      Helper->getFunctionType() != FunctionType::get(Ty, {Ty, Ty}, false))
    return false;
  IRBuilder<> B(&Div);
  Div.replaceAllUsesWith(
      B.CreateCall(Helper, {B.CreateFreeze(N), B.CreateFreeze(D)}));
  Div.eraseFromParent();
  return true;
}

static bool narrowMultiplier(BinaryOperator &Mul) {
  if (Mul.getOpcode() != Instruction::Mul || !Mul.getType()->isIntegerTy(16) ||
      isa<Constant>(Mul.getOperand(0)) || isa<Constant>(Mul.getOperand(1)))
    return false;

  Module &M = *Mul.getModule();
  const DataLayout &DL = M.getDataLayout();
  for (unsigned I : {1u, 0u}) {
    Value *V = Mul.getOperand(I);
    bool Unsigned = computeKnownBits(V, DL).countMinLeadingZeros() >= 8;
    if (!Unsigned && ComputeNumSignBits(V, DL) < 9)
      continue;
    Function *Helper = M.getFunction(Unsigned ? "__v6clang_mul_u8"
                                             : "__v6clang_mul_s8");
    // Standalone IR and builds without the header retain normal libcalls.
    if (!Helper || !Helper->hasFnAttribute("v6clang-rt-helper") ||
        Helper->getFunctionType() != FunctionType::get(
            Mul.getType(), {Mul.getType(), Type::getInt8Ty(M.getContext())}, false))
      continue;
    IRBuilder<> B(&Mul);
    // The runtime parameters are noundef, unlike speculative arithmetic.
    Value *Byte = B.CreateFreeze(B.CreateTrunc(V, B.getInt8Ty()));
    Value *Word = B.CreateFreeze(Mul.getOperand(1 - I));
    CallInst *Product = B.CreateCall(Helper, {Word, Byte});
    Mul.replaceAllUsesWith(Product);
    Mul.eraseFromParent();
    return true;
  }
  return false;
}

bool V6ClangTypeNarrowing::runOnFunction(Function &F) {
  if (DisableTypeNarrowing)
    return false;

  // Only run on V6CLANG target functions.
  // Check via the target triple.
  const std::string &Triple = F.getParent()->getTargetTriple();
  if (Triple.find("v6clang") == std::string::npos &&
      Triple.find("i8080") == std::string::npos)
    return false;

  bool Changed = false;

  // Phase 1: narrow i16 loop induction variables to i8 when their range
  // provably fits in 8 bits.  LSR commonly emits a `phi i16 [..., C]`
  // down-counter even when C fits in a byte, which costs ~14cc/iter on
  // the 8080 (DCX BC + MOV A,B + ORA C + JNZ) vs ~4cc (DCR r + JNZ).
  // MUST run first so that small-range loop counters (k<8 in crc_byte) are
  // already narrowed to i8 before Phase 2 counts i16 PHI siblings.
  SmallVector<PHINode *, 8> I16Phis;
  for (BasicBlock &BB : F)
    for (PHINode &PN : BB.phis())
      if (PN.getType()->isIntegerTy(16))
        I16Phis.push_back(&PN);
  // A secondary stride need not control the loop. Bound the stored values
  // before changing any recurrence; the unused final increment may wrap.
  auto &SE = getAnalysis<ScalarEvolutionWrapperPass>().getSE();
  SmallPtrSet<PHINode *, 4> NarrowStores;
  for (PHINode *PN : I16Phis) {
    if (PN->getNumIncomingValues() != 2 ||
        !llvm::any_of(PN->users(), [](User *U) { return isa<StoreInst>(U); }))
      continue;
    unsigned Init = isa<ConstantInt>(PN->getIncomingValue(0)) ? 0 : 1;
    Value *Inc = PN->getIncomingValue(1 - Init);
    if (!match(Inc, m_Add(m_Specific(PN), m_ConstantInt())) ||
        SE.getUnsignedRangeMax(SE.getSCEV(PN)).getActiveBits() > 8)
      continue;
    if (Inc->hasOneUse() ||
        SE.getUnsignedRangeMax(SE.getSCEV(Inc)).getActiveBits() <= 8)
      NarrowStores.insert(PN);
  }
  for (PHINode *PN : I16Phis)
    Changed |= narrowMaskedRecurrence(PN) || tryNarrowLoopIV(PN, NarrowStores.contains(PN));

  // Phase 2: narrow `(and i16 x, C)` where C < 256 to
  // `zext(and i8 (trunc x), C)`.  Runs after Phase 1 so the i16 PHI sibling
  // check reflects the post-narrowing loop structure (e.g. crc_byte's `k`
  // is now i8, so `crc` has no i16 siblings and the optimisation fires).
  SmallVector<BinaryOperator *, 16> AndOps;
  for (BasicBlock &BB : F)
    for (Instruction &I : BB)
      if (auto *BO = dyn_cast<BinaryOperator>(&I))
        if (BO->getOpcode() == Instruction::And &&
            BO->getType()->isIntegerTy(16))
          AndOps.push_back(BO);
  for (BinaryOperator *And : AndOps)
    Changed |= tryNarrowAndConst(And);

  // Phase 3: narrow zext i8 -> i16 feeding only narrow-safe users
  // (trunc, icmp-with-i8-const).  Re-collect after Phases 1-2 to catch
  // all new zext instructions they introduced.
  SmallVector<ZExtInst *, 16> ZExts;
  for (BasicBlock &BB : F)
    for (Instruction &I : BB)
      if (auto *ZExt = dyn_cast<ZExtInst>(&I))
        if (ZExt->getSrcTy()->isIntegerTy(8) &&
            ZExt->getDestTy()->isIntegerTy(16))
          ZExts.push_back(ZExt);
  for (ZExtInst *ZExt : ZExts)
    Changed |= tryNarrowZext(ZExt);

  if (!F.hasOptNone())
    for (BasicBlock &BB : F) {
      if (!F.hasOptSize())
        Changed |= mergeCounters(BB);
      for (Instruction &I : make_early_inc_range(BB))
        if (auto *BO = dyn_cast<BinaryOperator>(&I))
          Changed |=
              narrowDivisor(*BO) || (!F.hasOptSize() && narrowMultiplier(*BO));
    }

  return Changed;
}

bool V6ClangTypeNarrowing::tryNarrowLoopIV(PHINode *PN, bool BoundedStore) {
  if (PN->getNumIncomingValues() != 2)
    return false;

  // Find constant init and recurrence step.
  ConstantInt *InitC = nullptr;
  Instruction *StepI = nullptr;
  BasicBlock *PreBB = nullptr;
  BasicBlock *LatchBB = nullptr;
  for (unsigned i = 0; i < 2; ++i) {
    Value *V = PN->getIncomingValue(i);
    BasicBlock *BB = PN->getIncomingBlock(i);
    if (auto *CI = dyn_cast<ConstantInt>(V)) {
      if (InitC)
        return false; // two constant operands -> not a typical IV
      InitC = CI;
      PreBB = BB;
    } else if (auto *I = dyn_cast<Instruction>(V)) {
      if (StepI)
        return false;
      StepI = I;
      LatchBB = BB;
    } else {
      return false;
    }
  }
  if (!InitC || !StepI || !PreBB || !LatchBB)
    return false;
  if (InitC->getValue().getActiveBits() > 8)
    return false;

  // Without a range proof, require `add i16 %PN, K` with K = -1 or
  // K = +1 (up-counter). Both keep the IV inside [0, 255] when the init
  // and exit bound both fit in i8 and the sequence walks from one to the
  // other without crossing 256 (verified per-comparison below).
  auto *AddOp = dyn_cast<BinaryOperator>(StepI);
  if (!AddOp || AddOp->getOpcode() != Instruction::Add)
    return false;
  if (AddOp->getParent() != LatchBB)
    return false;
  Value *AddLHS = AddOp->getOperand(0);
  Value *AddRHS = AddOp->getOperand(1);
  ConstantInt *StepC = nullptr;
  if (AddLHS == PN)
    StepC = dyn_cast<ConstantInt>(AddRHS);
  else if (AddRHS == PN)
    StepC = dyn_cast<ConstantInt>(AddLHS);
  else
    return false;
  if (!StepC)
    return false;
  int64_t Step = StepC->getSExtValue();
  if (!BoundedStore && Step != -1 && Step != 1)
    return false;

  // Collect extra (non-AddOp) users of PN.  After narrowing, each will be
  // replaced by zext(i8 NewPN) — safe because the IV stays in [0, 255].
  // PHI users are rejected: per-edge zext placement is not implemented.
  SmallVector<Use *, 4> ExtraPNUses;
  for (Use &U : PN->uses()) {
    if (U.getUser() == AddOp)
      continue;
    if (isa<PHINode>(U.getUser()))
      return false;
    ExtraPNUses.push_back(&U);
  }

  // AddOp's users (apart from feeding back into PN) must be one of:
  //   * icmp eq/ne i16 %add, <constant fitting in i8>
  //   * inttoptr i16 %add to ptr, followed only by icmp eq/ne ptr %., null
  //
  // For step +1 the comparison constant must additionally be >= init (in
  // i16) so that the visited values [init, bound] all fit in i8. For step
  // -1 they fit by construction (init ≤ 255, decrement keeps us in
  // [bound, init] ⊆ [0, 255] as long as bound ≤ init; the canonical
  // shape produced by LSR uses bound = 0). For step +1 we reject the
  // inttoptr+icmp-null shape entirely since bound = 0 would force a
  // zero-iteration loop.
  uint64_t Init = InitC->getZExtValue();
  SmallVector<ICmpInst *, 2> CmpsDirect;
  SmallVector<ICmpInst *, 2> CmpsViaPtr;
  SmallVector<IntToPtrInst *, 2> IntToPtrs;
  // Collect extra (non-icmp, non-inttoptr, non-backedge) users of AddOp.
  // After narrowing, each will be replaced by zext(i8 NewAdd).
  // PHI users are rejected for the same reason as above.
  SmallVector<Use *, 4> ExtraAddUses;
  for (Use &U : AddOp->uses()) {
    if (U.getUser() == PN)
      continue;
    if (auto *Cmp = dyn_cast<ICmpInst>(U.getUser())) {
      if (!Cmp->isEquality())
        return false;
      Value *Other = Cmp->getOperand(0) == AddOp ? Cmp->getOperand(1)
                                                  : Cmp->getOperand(0);
      auto *OtherC = dyn_cast<ConstantInt>(Other);
      if (!OtherC || OtherC->getValue().getActiveBits() > 8)
        return false;
      uint64_t Bound = OtherC->getZExtValue();
      if (Step == 1 && Bound < Init)
        return false; // wrapping up-counter — not safe to narrow.
      if (Step == -1 && Bound > Init)
        return false; // wrapping down-counter — not safe to narrow.
      CmpsDirect.push_back(Cmp);
      continue;
    }
    if (auto *I2P = dyn_cast<IntToPtrInst>(U.getUser())) {
      if (Step != -1)
        return false; // ptr-null exit only meaningful for down-to-zero.
      for (User *UU : I2P->users()) {
        auto *Cmp = dyn_cast<ICmpInst>(UU);
        if (!Cmp || !Cmp->isEquality())
          return false;
        Value *Other = Cmp->getOperand(0) == I2P ? Cmp->getOperand(1)
                                                  : Cmp->getOperand(0);
        if (!isa<ConstantPointerNull>(Other))
          return false;
        CmpsViaPtr.push_back(Cmp);
      }
      IntToPtrs.push_back(I2P);
      continue;
    }
    // Any other user: collect for zext rewrite.
    // Reject PHI users — per-edge zext insertion is not implemented.
    if (isa<PHINode>(U.getUser()))
      return false;
    ExtraAddUses.push_back(&U);
  }

  // If extra IV uses exist but there is no icmp to prove the loop bound,
  // we cannot verify the range ⊆ [0, 255] without SCEV.  Defer Case A
  // (exit replaced by pointer comparison by LPI) to a future SCEV pass.
  if (!BoundedStore && (!ExtraPNUses.empty() || !ExtraAddUses.empty()) &&
      CmpsDirect.empty() && CmpsViaPtr.empty())
    return false;

  // All clear — rewrite.
  Type *I8Ty = Type::getInt8Ty(PN->getContext());

  // New i8 PHI in the same header, inserted before the old PN.
  IRBuilder<> PHBuilder(PN);
  PHINode *NewPN = PHBuilder.CreatePHI(I8Ty, 2, PN->getName() + ".narrow");
  NewPN->addIncoming(
      ConstantInt::get(I8Ty, InitC->getZExtValue() & 0xff), PreBB);

  // New i8 increment/decrement at the same point as the old AddOp.
  IRBuilder<> AddBuilder(AddOp);
  Value *NewAdd = AddBuilder.CreateAdd(
      NewPN, ConstantInt::getSigned(I8Ty, Step),
      AddOp->getName() + ".narrow");
  NewPN->addIncoming(NewAdd, LatchBB);

  // Rewrite extra PN users: old i16 IV → zext(i8 NewPN).
  // Insert the zext right after the header PHIs so it dominates every
  // loop-body instruction that previously used the i16 IV.
  if (!ExtraPNUses.empty()) {
    IRBuilder<> B(PN->getParent()->getFirstNonPHI());
    Value *Wide = B.CreateZExt(NewPN, PN->getType(),
                               NewPN->getName() + ".wide");
    for (Use *U : ExtraPNUses)
      U->set(Wide);
  }
  // Rewrite extra AddOp users: old i16 i.next → zext(i8 NewAdd).
  // Insert immediately after NewAdd (in the latch block).
  if (!ExtraAddUses.empty()) {
    IRBuilder<> B(cast<Instruction>(NewAdd)->getNextNode());
    Value *Wide = B.CreateZExt(NewAdd, AddOp->getType(),
                               NewAdd->getName() + ".wide");
    for (Use *U : ExtraAddUses)
      U->set(Wide);
  }

  // Rewrite direct icmp users.
  for (ICmpInst *Cmp : CmpsDirect) {
    IRBuilder<> B(Cmp);
    Value *Other = Cmp->getOperand(0) == AddOp ? Cmp->getOperand(1)
                                                : Cmp->getOperand(0);
    auto *OtherC = cast<ConstantInt>(Other);
    Value *NewOther =
        ConstantInt::get(I8Ty, OtherC->getZExtValue() & 0xff);
    Value *NewCmp = (Cmp->getOperand(0) == AddOp)
                        ? B.CreateICmp(Cmp->getPredicate(), NewAdd, NewOther)
                        : B.CreateICmp(Cmp->getPredicate(), NewOther, NewAdd);
    Cmp->replaceAllUsesWith(NewCmp);
    Cmp->eraseFromParent();
  }

  // Rewrite inttoptr+icmp-null chains to i8 compare against 0.
  for (ICmpInst *Cmp : CmpsViaPtr) {
    IRBuilder<> B(Cmp);
    Value *Zero = ConstantInt::get(I8Ty, 0);
    Value *NewCmp = B.CreateICmp(Cmp->getPredicate(), NewAdd, Zero);
    Cmp->replaceAllUsesWith(NewCmp);
    Cmp->eraseFromParent();
  }
  for (IntToPtrInst *I2P : IntToPtrs) {
    if (I2P->use_empty())
      I2P->eraseFromParent();
  }

  // Break the dead i16 cycle: PN holds AddOp as its latch incoming value,
  // so AddOp->use_empty() is false even after the icmp has been replaced.
  // Clear the latch slot first (AddOp no longer used by PN), then erase both.
  PN->setIncomingValueForBlock(LatchBB, UndefValue::get(PN->getType()));
  // AddOp's only remaining user was the PN backedge; now it is truly dead.
  AddOp->eraseFromParent(); // also clears AddOp's use of PN
  // PN's sole user was AddOp (just erased); PN is now dead too.
  PN->eraseFromParent();
  return true;
}

FunctionPass *llvm::createV6ClangTypeNarrowingPass() {
  return new V6ClangTypeNarrowing();
}
