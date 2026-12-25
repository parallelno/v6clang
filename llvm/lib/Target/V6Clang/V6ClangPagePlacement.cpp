//===-- V6ClangPagePlacement.cpp - Page layout of ordinary BSS globals -----===//

#include "V6Clang.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/Analysis/BlockFrequencyInfo.h"
#include "llvm/Analysis/BranchProbabilityInfo.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/Pass.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Target/TargetLoweringObjectFile.h"
#include "llvm/Target/TargetMachine.h"

using namespace llvm;

namespace {
static cl::opt<bool> ReportPages("v6clang-report-page-placement",
    cl::desc("Report ranked V6CLANG page placement candidates"), cl::Hidden);

struct Candidate {
  GlobalVariable *Object;
  uint64_t Score;
};

static SmallVector<Candidate> rankCandidates(Module &M) {
  MapVector<GlobalVariable *, uint64_t> Counts;
  for (Function &F : M) {
    if (F.isDeclaration() || F.hasOptNone() || F.hasOptSize())
      continue;
    SmallVector<std::pair<GlobalVariable *, BasicBlock *>, 8> Sites;
    for (BasicBlock &BB : F) {
      for (Instruction &I : BB) {
        auto *GEP = dyn_cast<GetElementPtrInst>(&I);
        if (!GEP || !GEP->getResultElementType()->isIntegerTy(8) ||
            (GEP->getNumIndices() != 1 &&
             (GEP->getNumIndices() != 2 ||
              !PatternMatch::match(GEP->getOperand(1), PatternMatch::m_Zero()))))
          continue;
        auto *GV = dyn_cast<GlobalVariable>(GEP->getPointerOperand());
        if (!GV || !GV->hasLocalLinkage() || !GV->hasInitializer() ||
            !GV->getInitializer()->isNullValue() || GV->isConstant() ||
            GV->hasSection() || GV->hasComdat() || GV->isThreadLocal() ||
            GV->getAddressSpace() || GV->getAlign().valueOrOne() >= Align(256) ||
            !GV->getValueType()->isArrayTy())
          continue;
        // Count address formation, not the loads and stores sharing it.
        // A shared extension or one outside this block can remain live
        // even after selecting a page address.
        auto *Index = dyn_cast<ZExtInst>(GEP->getOperand(GEP->getNumIndices()));
        if (!Index || !Index->getSrcTy()->isIntegerTy(8) ||
            Index->getParent() != &BB || !Index->hasOneUse() ||
            !llvm::any_of(GEP->users(), [&](User *U) {
              return isa<LoadInst>(U) ||
                     (isa<StoreInst>(U) &&
                      cast<StoreInst>(U)->getPointerOperand() == GEP);
            }))
          continue;
        Sites.emplace_back(GV, &BB);
      }
    }
    if (Sites.empty())
      continue;
    DominatorTree DT(F);
    LoopInfo LI(DT);
    BranchProbabilityInfo BPI(F, LI, nullptr, &DT);
    BlockFrequencyInfo BFI(F, BPI, LI);
    for (auto [GV, BB] : Sites) {
      if (!LI.getLoopFor(BB))
        continue;
      // Static frequencies are relative weights, not measured trip counts.
      uint64_t Weight = BFI.getBlockFreq(BB).getFrequency() /
                        BFI.getEntryFreq().getFrequency();
      Counts[GV] = SaturatingAdd(Counts[GV], Weight);
    }
  }
  SmallVector<Candidate> Ranked;
  for (auto [GV, Count] : Counts)
    Ranked.push_back({GV, Count});
  llvm::stable_sort(Ranked, [](const Candidate &A, const Candidate &B) {
    return A.Score > B.Score;
  });
  return Ranked;
}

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
  if (ReportPages)
    for (auto C : rankCandidates(M))
      errs() << "V6CLANG page candidate: " << C.Object->getName()
             << " score=" << C.Score << '\n';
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
