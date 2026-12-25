//===-- V6ClangLoopArithmetic.cpp - Arithmetic recurrences before LSR
//-------===//

#include "V6Clang.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/ScalarEvolutionExpressions.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/Pass.h"
#include <optional>

using namespace llvm;
using namespace PatternMatch;

namespace {
class V6ClangLoopArithmetic : public FunctionPass {
public:
  static char ID;
  V6ClangLoopArithmetic() : FunctionPass(ID) {}

  StringRef getPassName() const override { return "V6CLANG Loop Arithmetic"; }

  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.addRequired<LoopInfoWrapperPass>();
    AU.addRequired<ScalarEvolutionWrapperPass>();
    AU.setPreservesCFG();
  }

  bool runOnFunction(Function &F) override;
};
} // namespace

char V6ClangLoopArithmetic::ID = 0;

static std::optional<unsigned> unitStart(Value *IV, Loop &L,
                                         ScalarEvolution &SE, unsigned Trips) {
  auto *AR = dyn_cast<SCEVAddRecExpr>(SE.getSCEV(IV));
  if (!AR || AR->getLoop() != &L || !AR->isAffine() ||
      !AR->getStepRecurrence(SE)->isOne())
    return std::nullopt;
  auto *Init = dyn_cast<SCEVConstant>(AR->getStart());
  if (!Init)
    return std::nullopt;
  unsigned Start = Init->getAPInt().getZExtValue();
  // The unused increment after the last iteration is allowed to wrap.
  if (Trips > (1u << IV->getType()->getIntegerBitWidth()) - Start)
    return std::nullopt;
  return Start;
}

static bool reduceRemainder(BinaryOperator &Rem, Loop &L, ScalarEvolution &SE,
                            unsigned Trips) {
  Value *Input = Rem.getOperand(0);
  auto *Mod = dyn_cast<ConstantInt>(Rem.getOperand(1));
  if (!Mod || !Rem.getType()->isIntegerTy(8) || Mod->isZero() ||
      Mod->getValue().isPowerOf2() || Mod->getZExtValue() > 128)
    return false;
  for (User *U : Input->users())
    if (match(U, m_UDiv(m_Specific(Input), m_Specific(Mod))))
      return false;

  // Query the actual byte operand, not a wider IV before truncation.
  auto Start = unitStart(Input, L, SE, Trips);
  if (!Start)
    return false;

  unsigned M = Mod->getZExtValue();
  bool Biased = Rem.hasOneUse() &&
                match(*Rem.user_begin(), m_Add(m_Specific(&Rem), m_One()));
  auto *Result = Biased ? cast<Instruction>(*Rem.user_begin()) : &Rem;
  BasicBlock *BB = L.getHeader();
  IRBuilder<> B(BB->getTerminator());
  auto *R = PHINode::Create(B.getInt8Ty(), 2, "period", &BB->front());
  R->addIncoming(B.getInt8(*Start % M + Biased), L.getLoopPreheader());
  Value *Next = B.CreateAdd(R, B.getInt8(1));
  Value *Reset = B.CreateICmpEQ(R, B.getInt8(M - 1 + Biased));
  R->addIncoming(B.CreateSelect(Reset, B.getInt8(Biased), Next), BB);
  SE.forgetValue(&Rem);
  Result->replaceAllUsesWith(R);
  if (Biased)
    Result->eraseFromParent();
  Rem.eraseFromParent();
  // A dead truncation still asks LSR to retain the original counter.
  if (auto *Trunc = dyn_cast<TruncInst>(Input); Trunc && Trunc->use_empty()) {
    SE.forgetValue(Trunc);
    Trunc->eraseFromParent();
  }
  return true;
}

static bool reduceSquare(BinaryOperator &Mul, Loop &L, ScalarEvolution &SE,
                         unsigned Trips) {
  Value *IV = Mul.getOperand(0);
  if (!Mul.getType()->isIntegerTy(16) || IV != Mul.getOperand(1) ||
      !Mul.hasOneUse() || !isa<PHINode>(IV))
    return false;
  auto Start = unitStart(IV, L, SE, Trips);
  if (!Start)
    return false;
  BasicBlock *BB = L.getHeader();
  IRBuilder<> B(BB->getTerminator());
  auto *Sq = PHINode::Create(B.getInt16Ty(), 2, "square", &BB->front());
  Sq->addIncoming(B.getInt16(*Start * *Start), L.getLoopPreheader());
  // (i+1)^2 = i^2 + 2*i + 1, modulo the original product width.
  Value *Delta = B.CreateAdd(B.CreateAdd(IV, IV), B.getInt16(1));
  Sq->addIncoming(B.CreateAdd(Sq, Delta), BB);
  SE.forgetValue(&Mul);
  Mul.replaceAllUsesWith(Sq);
  Mul.eraseFromParent();
  return true;
}

bool V6ClangLoopArithmetic::runOnFunction(Function &F) {
  if (F.hasOptNone())
    return false;
  auto &LI = getAnalysis<LoopInfoWrapperPass>().getLoopInfo();
  auto &SE = getAnalysis<ScalarEvolutionWrapperPass>().getSE();
  bool Changed = false;
  for (BasicBlock &BB : F) {
    Loop *L = LI.getLoopFor(&BB);
    if (!L || L->getNumBlocks() != 1 || !L->getLoopPreheader() ||
        L->getLoopLatch() != &BB)
      continue;
    BinaryOperator *Rem = nullptr, *Square = nullptr;
    for (Instruction &I : BB)
      if (I.getOpcode() == Instruction::URem)
        Rem = cast<BinaryOperator>(&I);
      else if (I.getOpcode() == Instruction::Mul &&
               I.getOperand(0) == I.getOperand(1))
        Square = cast<BinaryOperator>(&I);
    if (!Rem && !Square)
      continue;
    unsigned Trips = SE.getSmallConstantTripCount(L);
    if (Trips < 8)
      continue;
    if (Rem)
      Changed |= reduceRemainder(*Rem, *L, SE, Trips);
    if (Square)
      Changed |= reduceSquare(*Square, *L, SE, Trips);
  }
  return Changed;
}

FunctionPass *llvm::createV6ClangLoopArithmeticPass() {
  return new V6ClangLoopArithmetic();
}
