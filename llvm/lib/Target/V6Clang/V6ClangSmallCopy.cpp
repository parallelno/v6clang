//===-- V6ClangSmallCopy.cpp - Small fixed-size transfers -----------------===//
//
// Part of the V6CLANG backend for LLVM.
//
//===----------------------------------------------------------------------===//

#include "V6Clang.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/Pass.h"
#include "llvm/Support/CommandLine.h"

using namespace llvm;

static cl::opt<bool> DisableSmallCopy(
    "v6clang-disable-small-copy", cl::Hidden,
    cl::desc("Disable V6CLANG small constant memcpy and exchange lowering"));

namespace {

// Keep the whole walk together: independently selected byte accesses can
// otherwise spill and recompute both addresses for almost every byte.
static void emitTransfer(MemCpyInst &At, Value *Left, Value *Right,
                         unsigned Size, bool Exchange) {
  std::string Code;
  for (unsigned I = 0; I != Size; ++I) {
    if (I)
      Code += "\n\tINX H\n\tINX D\n\t";
    Code += Exchange ? "LDAX D\n\tMOV B, M\n\tMOV M, A\n\tMOV A, B\n\tSTAX D"
                     : "LDAX D\n\tMOV M, A";
  }

  // Tie the two post-incremented pairs to their inputs. Neither INX nor
  // the byte transfers affect flags, and only the exchange needs B.
  IRBuilder<> Builder(&At);
  Type *Ptr = Builder.getPtrTy();
  auto *Ty = FunctionType::get(StructType::get(Ptr, Ptr), {Ptr, Ptr}, false);
  StringRef Constraints = Exchange ? "={hl},={de},0,1,~{a},~{b},~{memory}"
                                   : "={hl},={de},0,1,~{a},~{memory}";
  InlineAsm *Asm = InlineAsm::get(Ty, Code, Constraints, true);
  Builder.CreateCall(Ty, Asm, {Left, Right})->setDoesNotThrow();
}

static unsigned copySize(const MemCpyInst *Copy) {
  if (!Copy || Copy->isVolatile() || Copy->hasOperandBundles() ||
      Copy->getDestAddressSpace() || Copy->getSourceAddressSpace())
    return 0;
  auto *Length = dyn_cast<ConstantInt>(Copy->getLength());
  if (!Length || Length->getValue().ugt(8))
    return 0;
  return Length->getZExtValue();
}

// tmp <- left; left <- right; right <- tmp. The middle memcpy requires
// equal or disjoint ranges, so exchanging one byte at a time is safe.
// The temporary must have no other observers, including derived pointers.
static bool tryExchange(MemCpyInst &Save, unsigned Size,
                        BasicBlock::iterator &Next) {
  auto *Tmp = dyn_cast<AllocaInst>(Save.getRawDest());
  if (!Tmp || !Tmp->isStaticAlloca() || Tmp->isUsedWithInAlloca() ||
      Tmp->isSwiftError())
    return false;
  auto *Move = dyn_cast_or_null<MemCpyInst>(Save.getNextNonDebugInstruction());
  if (copySize(Move) != Size || Move->getRawDest() != Save.getRawSource())
    return false;
  auto *Restore =
      dyn_cast_or_null<MemCpyInst>(Move->getNextNonDebugInstruction());
  if (copySize(Restore) != Size ||
      Restore->getRawDest() != Move->getRawSource() ||
      Restore->getRawSource() != Tmp)
    return false;

  SmallVector<LifetimeIntrinsic *, 2> Lifetimes;
  for (User *U : Tmp->users()) {
    if (U == &Save || U == Restore)
      continue;
    if (auto *Lifetime = dyn_cast<LifetimeIntrinsic>(U))
      Lifetimes.push_back(Lifetime);
    else
      return false;
  }

  emitTransfer(Save, Move->getRawDest(), Move->getRawSource(), Size, true);
  for (auto *Lifetime : Lifetimes)
    Lifetime->eraseFromParent();
  Save.eraseFromParent();
  Move->eraseFromParent();
  Next = Restore->eraseFromParent();
  Tmp->eraseFromParent();
  return true;
}

class V6ClangSmallCopy : public FunctionPass {
public:
  static char ID;
  V6ClangSmallCopy() : FunctionPass(ID) {}

  StringRef getPassName() const override { return "V6CLANG small copies"; }

  bool runOnFunction(Function &F) override {
    if (DisableSmallCopy || skipFunction(F) || F.hasOptSize())
      return false;
    bool Changed = false;
    for (BasicBlock &BB : F) {
      for (auto I = BB.begin(); I != BB.end();) {
        auto *Copy = dyn_cast<MemCpyInst>(&*I++);
        unsigned Size = copySize(Copy);
        // SelectionDAG already handles byte and word copies directly.
        if (Size < 3)
          continue;
        if (tryExchange(*Copy, Size, I)) {
          Changed = true;
          continue;
        }
        emitTransfer(*Copy, Copy->getRawDest(), Copy->getRawSource(), Size,
                     false);
        Copy->eraseFromParent();
        Changed = true;
      }
    }
    return Changed;
  }
};

} // end anonymous namespace

char V6ClangSmallCopy::ID = 0;

FunctionPass *llvm::createV6ClangSmallCopyPass() {
  return new V6ClangSmallCopy();
}
