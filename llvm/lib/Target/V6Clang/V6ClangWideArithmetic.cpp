//===-- V6ClangWideArithmetic.cpp - Lower wide integer operations ----------===//
//
// Part of the V6CLANG backend for LLVM.
//
//===----------------------------------------------------------------------===//

#include "V6Clang.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/Pass.h"
#include <algorithm>
#include <string>

using namespace llvm;

namespace {

// Four input words cannot all live in the three register pairs. Keep each
// carry chain indivisible, but pass CY between the two halves as an ordinary
// spillable byte: even a stack-relative reload can overwrite CY via DAD SP.
static Value *emit(IRBuilder<> &B, Type *Result, StringRef Code,
                   StringRef Constraints, ArrayRef<Value *> Inputs) {
  SmallVector<Type *, 3> Types;
  for (Value *Input : Inputs)
    Types.push_back(Input->getType());
  auto *FT = FunctionType::get(Result, Types, false);
  auto *Asm = InlineAsm::get(FT, Code, Constraints, /*hasSideEffects=*/false);
  auto *Call = B.CreateCall(FT, Asm, Inputs);
  Call->setDoesNotAccessMemory();
  Call->setDoesNotThrow();
  return Call;
}

static Value *low(IRBuilder<> &B, Value *X) {
  return B.CreateTrunc(X, B.getInt16Ty());
}

static Value *high(IRBuilder<> &B, Value *X) {
  return low(B, B.CreateLShr(X, 16));
}

static Value *join(IRBuilder<> &B, Value *Lo, Value *Hi) {
  return B.CreateOr(B.CreateZExt(Lo, B.getInt32Ty()),
                    B.CreateShl(B.CreateZExt(Hi, B.getInt32Ty()), 16));
}

static Value *addWords(IRBuilder<> &B, Value *X, Value *Y, bool Subtract) {
  auto *Pair = StructType::get(B.getInt16Ty(), B.getInt8Ty());
  StringRef LowCode = Subtract
      ? "MOV A,L\nSUB E\nMOV L,A\nMOV A,H\nSBB D\nMOV H,A\nSBB A"
      : "DAD D\nSBB A";
  Value *Sum = emit(B, Pair, LowCode, "={hl},={a},0,{de},~{flags}",
                    {low(B, X), low(B, Y)});
  Value *Carry = B.CreateExtractValue(Sum, 1);
  Value *Hi = emit(B, Pair,
                   Subtract ? "RRC\nMOV A,L\nSBB E\nMOV L,A\nMOV A,H\nSBB D\nMOV H,A"
                            : "RRC\nMOV A,L\nADC E\nMOV L,A\nMOV A,H\nADC D\nMOV H,A",
                   "={hl},={a},0,{de},1,~{flags}",
                   {high(B, X), high(B, Y), Carry});
  return join(B, B.CreateExtractValue(Sum, 0), B.CreateExtractValue(Hi, 0));
}

static Value *unsignedLess(IRBuilder<> &B, Value *X, Value *Y, bool Invert) {
  Value *Borrow = emit(B, B.getInt8Ty(), "MOV A,L\nCMP E\nMOV A,H\nSBB D\nSBB A",
                       "={a},{hl},{de},~{flags}", {low(B, X), low(B, Y)});
  Value *Mask = emit(B, B.getInt8Ty(),
                     "RRC\nMOV A,L\nSBB E\nMOV A,H\nSBB D\nSBB A",
                     "={a},{hl},{de},0,~{flags}",
                     {high(B, X), high(B, Y), Borrow});
  return Invert ? B.CreateICmpEQ(Mask, B.getInt8(0))
                : B.CreateICmpNE(Mask, B.getInt8(0));
}

static Value *shiftLeft(IRBuilder<> &B, Value *X, unsigned N, bool FoldXor) {
  std::string Code;
  if (FoldXor)
    Code = "MOV B,H\nMOV C,L\n";
  if (N >= 8) {
    // Shift the surviving 24 bits in A:HL, then slide up one byte.
    Code += "MOV A,E\n";
    for (unsigned I = 8; I < N; ++I)
      Code += "DAD H\nADC A\n";
    Code += FoldXor ? "XRA D\nMOV D,A\nMOV A,H\nXRA E\nMOV E,A\n"
                      "MOV A,L\nXRA B\nMOV H,A\nMOV L,C"
                    : "MOV D,A\nMOV E,H\nMOV H,L\nMVI L,0";
  } else if (N <= 2) {
    for (unsigned I = 0; I < N; ++I)
      Code += "DAD H\nMOV A,E\nADC A\nMOV E,A\nMOV A,D\nADC A\nMOV D,A\n";
  } else {
    // DAD affects only CY. Keep the original H in A while doubling both
    // halves, then insert the N bits that crossed the word boundary.
    if (!FoldXor)
      Code += "MOV A,H\n";
    for (unsigned I = 0; I < N; ++I)
      Code += "DAD H\n";
    if (FoldXor)
      Code += "MOV A,L\nXRA C\nMOV L,A\nMOV A,H\nXRA B\nMOV H,A\n"
              "MOV A,B\nMOV B,D\nMOV C,E\n";
    Code += "XCHG\n";
    for (unsigned I = 0; I < N; ++I)
      Code += "DAD H\n";
    for (unsigned I = 0; I < std::min(N, 8 - N); ++I)
      Code += N < 4 ? "RLC\n" : "RRC\n";
    Code += "ANI " + std::to_string((1u << N) - 1) + "\nORA L\n";
    if (FoldXor)
      Code += "XRA C\nMOV L,A\nMOV A,H\nXRA B\nMOV H,A\nXCHG";
    else
      Code += "MOV L,A\nXCHG";
  }
  auto *Pair = StructType::get(B.getInt16Ty(), B.getInt16Ty());
  Value *Result = emit(B, Pair, Code,
                       FoldXor ? "={hl},={de},0,1,~{flags},~{a},~{bc}"
                               : "={hl},={de},0,1,~{flags},~{a}",
                       {low(B, X), high(B, X)});
  return join(B, B.CreateExtractValue(Result, 0),
              B.CreateExtractValue(Result, 1));
}

static Value *shiftRight(IRBuilder<> &B, Value *X, unsigned N) {
  std::string Code;
  if (N <= 2) {
    for (unsigned I = 0; I < N; ++I)
      Code += "MOV A,D\nORA A\nRAR\nMOV D,A\nMOV A,E\nRAR\nMOV E,A\n"
              "MOV A,H\nRAR\nMOV H,A\nMOV A,L\nRAR\nMOV L,A\n";
  } else if (N >= 12 && N < 16) {
    // The result is (DE << (16-N)) | (H >> (N-8)). Accumulate the
    // overflow byte in A instead of shifting three bytes to the right.
    Code = "MOV A,H\n";
    for (unsigned I = N; I < 16; ++I)
      Code += "RLC\n";
    Code += "ANI " + std::to_string((1u << (16 - N)) - 1) +
            "\nMOV L,A\nXCHG\nXRA A\n";
    for (unsigned I = N; I < 16; ++I)
      Code += "DAD H\nADC A\n";
    Code += "MOV D,A\nMOV A,L\nORA E\nMOV L,A\nMOV E,D\nMVI D,0";
  } else {
    return nullptr;
  }
  auto *Pair = StructType::get(B.getInt16Ty(), B.getInt16Ty());
  Value *Result = emit(B, Pair, Code, "={hl},={de},0,1,~{flags},~{a}",
                       {low(B, X), high(B, X)});
  return join(B, B.CreateExtractValue(Result, 0),
              B.CreateExtractValue(Result, 1));
}

static Value *lower(Instruction &I, SmallVectorImpl<Instruction *> &Fused) {
  IRBuilder<> B(&I);
  if (auto *Cmp = dyn_cast<ICmpInst>(&I)) {
    if (!Cmp->isUnsigned() || !Cmp->getOperand(0)->getType()->isIntegerTy(32))
      return nullptr;
    Value *X = Cmp->getOperand(0), *Y = Cmp->getOperand(1);
    if (isa<Constant>(X) || isa<Constant>(Y))
      return nullptr;
    if (Cmp->getPredicate() == ICmpInst::ICMP_UGT ||
        Cmp->getPredicate() == ICmpInst::ICMP_ULE)
      std::swap(X, Y);
    return unsignedLess(B, X, Y, !Cmp->isStrictPredicate());
  }
  if (!I.getType()->isIntegerTy(32))
    return nullptr;
  if (auto *II = dyn_cast<IntrinsicInst>(&I)) {
    if (II->getIntrinsicID() != Intrinsic::umax &&
        II->getIntrinsicID() != Intrinsic::umin)
      return nullptr;
    Value *X = II->getArgOperand(0), *Y = II->getArgOperand(1);
    if (isa<Constant>(X) || isa<Constant>(Y))
      return nullptr;
    bool IsMax = II->getIntrinsicID() == Intrinsic::umax;
    return B.CreateSelect(unsignedLess(B, X, Y, IsMax), X, Y);
  }
  if (I.getOpcode() != Instruction::Add && I.getOpcode() != Instruction::Sub &&
      I.getOpcode() != Instruction::Shl && I.getOpcode() != Instruction::LShr)
    return nullptr;
  Value *X = I.getOperand(0), *Y = I.getOperand(1);
  if (isa<Constant>(X) || llvm::all_of(I.users(), [](User *U) {
        return isa<TruncInst>(U) && U->getType()->getIntegerBitWidth() <= 16;
      }))
    return nullptr;
  if (I.isShift()) {
    auto *Amount = dyn_cast<ConstantInt>(Y);
    if (!Amount || Amount->isZero() || Amount->getZExtValue() >= 16)
      return nullptr;
    if (I.getOpcode() == Instruction::LShr)
      return shiftRight(B, X, Amount->getZExtValue());
    // Fuse a single consuming XOR while the original bytes are still
    // available. Do not keep a second 32-bit value live across the shift.
    auto *Use = I.hasOneUse() ? dyn_cast<BinaryOperator>(*I.user_begin()) : nullptr;
    if (Amount->getZExtValue() > 2 && Use && Use->getOpcode() == Instruction::Xor &&
        (Use->getOperand(0) == X || Use->getOperand(1) == X)) {
      Value *Result = shiftLeft(B, X, Amount->getZExtValue(), true);
      Use->replaceAllUsesWith(Result);
      Fused.push_back(Use);
      Fused.push_back(&I);
      return nullptr;
    }
    return shiftLeft(B, X, Amount->getZExtValue(), false);
  }
  // Favor loop-carried sums. Straight-line argument adds can otherwise pay
  // more in fixed-register setup than they save by avoiding the carry test.
  if (!isa<Constant>(Y) && (isa<PHINode>(X) || isa<PHINode>(Y)))
    return addWords(B, X, Y, I.getOpcode() == Instruction::Sub);
  return nullptr;
}

class V6ClangWideArithmetic : public FunctionPass {
public:
  static char ID;
  V6ClangWideArithmetic() : FunctionPass(ID) {}

  StringRef getPassName() const override { return "V6CLANG wide arithmetic"; }

  bool runOnFunction(Function &F) override {
    if (skipFunction(F) || F.hasOptSize())
      return false;
    bool Changed = false;
    SmallVector<Instruction *, 4> Fused;
    for (BasicBlock &BB : F)
      for (Instruction &I : make_early_inc_range(BB))
        if (Value *Replacement = lower(I, Fused)) {
          I.replaceAllUsesWith(Replacement);
          I.eraseFromParent();
          Changed = true;
        }
    for (Instruction *I : Fused)
      I->eraseFromParent();
    return Changed || !Fused.empty();
  }

  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.setPreservesCFG();
  }
};

char V6ClangWideArithmetic::ID = 0;

} // namespace

FunctionPass *llvm::createV6ClangWideArithmeticPass() {
  return new V6ClangWideArithmetic();
}
