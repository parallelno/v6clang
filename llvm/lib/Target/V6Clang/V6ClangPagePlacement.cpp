//===-- V6ClangPagePlacement.cpp - Page layout of ordinary BSS globals -----===//

#include "V6Clang.h"
#include "llvm/IR/Module.h"
#include "llvm/Pass.h"
#include "llvm/Target/TargetLoweringObjectFile.h"
#include "llvm/Target/TargetMachine.h"

using namespace llvm;

namespace {
class V6ClangPagePlacement : public ModulePass {
  const TargetMachine &TM;

public:
  static char ID;
  explicit V6ClangPagePlacement(const TargetMachine &TM)
      : ModulePass(ID), TM(TM) {}

  StringRef getPassName() const override { return "V6CLANG Page Placement"; }

  bool runOnModule(Module &M) override;
};
} // namespace

char V6ClangPagePlacement::ID = 0;

bool V6ClangPagePlacement::runOnModule(Module &M) {
  if (TM.getDataSections())
    return false;

  // The input section already starts on its strictest alignment. A short
  // prefix before its first anchor would force a second alignment gap.
  // Move only byte-aligned fillers, preserving the layout between anchors.
  SmallVector<GlobalVariable *, 8> Prefix;
  uint64_t Bytes = 0;
  for (GlobalVariable &GV : M.globals()) {
    if (GV.isDeclarationForLinker() || GV.hasSection() || GV.hasComdat() ||
        GV.isThreadLocal() || GV.hasCommonLinkage() || GV.isWeakForLinker() ||
        !TargetLoweringObjectFile::getKindForGlobal(&GV, TM).isBSS())
      continue;
    Align A = M.getDataLayout().getPreferredAlign(&GV);
    if (A >= Align(256)) {
      if (isAligned(A, Bytes))
        return false;
      for (auto *Filler : Prefix) {
        Filler->removeFromParent();
        M.insertGlobalVariable(Filler);
      }
      return true;
    }
    if (A != Align(1))
      return false;
    Prefix.push_back(&GV);
    Bytes += M.getDataLayout().getTypeAllocSize(GV.getValueType());
  }
  return false;
}

ModulePass *llvm::createV6ClangPagePlacementPass(const TargetMachine &TM) {
  return new V6ClangPagePlacement(TM);
}
