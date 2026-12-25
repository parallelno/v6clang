//===-- V6ClangPagePlacement.cpp - Page layout of indexed globals -----------===//

#include "V6Clang.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/BlockFrequencyInfo.h"
#include "llvm/Analysis/BranchProbabilityInfo.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/TargetLibraryInfo.h"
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
static cl::opt<bool> AutoPages("v6clang-auto-page-placement",
    cl::desc("Align hot arrays for V6CLANG page addressing"),
    cl::init(false));

struct Candidate {
  GlobalVariable *Object;
  uint64_t Score;
  bool Shared;
};

static bool isPageIndex(Value *Index, bool Word) {
  using namespace PatternMatch;
  if (auto *Ext = dyn_cast<ZExtInst>(Index)) {
    if (!Ext->getSrcTy()->isIntegerTy(8))
      return false;
    if (!Word)
      return true;
    Index = Ext->getOperand(0);
  }
  const APInt *Mask;
  return match(Index, m_And(m_Value(), m_APInt(Mask))) &&
         Mask->ule(Word ? 127 : 255);
}

static bool accessesMemory(Value *Ptr) {
  return llvm::any_of(Ptr->users(), [Ptr](User *U) {
    if (auto *Store = dyn_cast<StoreInst>(U))
      return Store->getPointerOperand() == Ptr;
    return isa<LoadInst>(U);
  });
}

static bool startsPageCursor(GetElementPtrInst *Base) {
  for (User *U : Base->users()) {
    auto *Phi = dyn_cast<PHINode>(U);
    if (!Phi || Phi->getNumIncomingValues() != 2 || !accessesMemory(Phi))
      continue;
    for (Value *V : Phi->incoming_values()) {
      auto *Step = dyn_cast<GetElementPtrInst>(V);
      if (Step && Step->getPointerOperand() == Phi &&
          Step->getSourceElementType()->isIntegerTy(8) &&
          Step->getNumIndices() == 1 &&
          PatternMatch::match(Step->getOperand(1), PatternMatch::m_SpecificInt(256)))
        return true;
    }
  }
  return false;
}

static SmallVector<Candidate> rankCandidates(Module &M) {
  MapVector<GlobalVariable *, uint64_t> Counts;
  SmallPtrSet<GlobalVariable *, 8> Shared;
  TargetLibraryInfoImpl TLII(Triple(M.getTargetTriple()));
  for (Function &F : M) {
    if (F.isDeclaration() || F.hasOptNone() || (F.hasOptSize() && !AutoPages))
      continue;
    SmallVector<GetElementPtrInst *, 8> Sites;
    for (BasicBlock &BB : F) {
      for (Instruction &I : BB) {
        auto *GEP = dyn_cast<GetElementPtrInst>(&I);
        if (!GEP || (!GEP->getResultElementType()->isIntegerTy(8) &&
                     !GEP->getResultElementType()->isIntegerTy(16)) ||
            (GEP->getNumIndices() != 1 &&
             (GEP->getNumIndices() != 2 ||
              !PatternMatch::match(GEP->getOperand(1), PatternMatch::m_Zero()))))
          continue;
        auto *GV = dyn_cast<GlobalVariable>(GEP->getPointerOperand());
        if (!GV || !GV->hasInitializer() || !GV->canIncreaseAlignment() ||
            (!GV->hasLocalLinkage() &&
             !(GV->hasExternalLinkage() && GV->isDSOLocal())) ||
            GV->hasSection() || GV->hasComdat() || GV->isThreadLocal() ||
            GV->getAddressSpace() || GV->getAlign().valueOrOne() >= Align(256) ||
            !GV->getValueType()->isArrayTy())
          continue;
        // Charge each base addition once, never the shared extension or
        // every load along a cursor initialized by this address.
        auto *Index = dyn_cast<Instruction>(GEP->getOperand(GEP->getNumIndices()));
        // Across blocks the selector sees an opaque 16-bit register.
        if (!Index || Index->getParent() != &BB ||
            !isPageIndex(Index, GEP->getResultElementType()->isIntegerTy(16)) ||
            (!accessesMemory(GEP) && !startsPageCursor(GEP)))
          continue;
        Sites.push_back(GEP);
      }
    }
    if (Sites.empty())
      continue;
    DominatorTree DT(F);
    LoopInfo LI(DT);
    BranchProbabilityInfo BPI(F, LI, nullptr, &DT);
    BlockFrequencyInfo BFI(F, BPI, LI);
    AssumptionCache AC(F);
    TargetLibraryInfo TLI(TLII, &F);
    ScalarEvolution SE(F, TLI, AC, DT, LI);
    DenseMap<std::pair<BasicBlock *, Value *>, GlobalVariable *> Bases;
    for (auto *GEP : Sites) {
      auto *GV = cast<GlobalVariable>(GEP->getPointerOperand());
      auto *BB = GEP->getParent();
      Loop *L = LI.getLoopFor(BB);
      if (!L)
        continue;
      // Scale conditional accesses by their fraction of loop iterations.
      // Otherwise BFI gives the same weight to 20 and 512 iterations.
      uint64_t Freq = BFI.getBlockFreq(BB).getFrequency();
      uint64_t Weight = Freq / BFI.getEntryFreq().getFrequency();
      if (!L->getParentLoop()) {
        uint64_t Header = BFI.getBlockFreq(L->getHeader()).getFrequency();
        if (unsigned Trips = SE.getSmallConstantTripCount(L); Trips && Header)
          Weight = SaturatingMultiply(Freq, uint64_t(Trips)) / Header;
      }
      if (!Weight)
        continue;
      auto &First = Bases[{BB, GEP->getOperand(GEP->getNumIndices())}];
      if (!First)
        First = GV;
      else if (First != GV) {
        Shared.insert(First);
        Shared.insert(GV);
      }
      Counts[GV] = SaturatingAdd(Counts[GV], Weight);
    }
  }
  SmallVector<Candidate> Ranked;
  for (auto [GV, Count] : Counts)
    Ranked.push_back({GV, Count, Shared.contains(GV)});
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

static bool alignCandidates(Module &M, const TargetMachine &TM) {
  auto Ranked = rankCandidates(M);
  auto WholePages = [&](GlobalVariable *GV) {
    return TargetLoweringObjectFile::getKindForGlobal(GV, TM).isBSS() &&
           isAligned(Align(256), M.getDataLayout().getTypeAllocSize(GV->getValueType()));
  };
  // Whole-page arrays placed together pay for just one leading gap.
  // Compare that group with the cost of promoting each array separately.
  uint64_t GroupScore = 0;
  for (auto C : Ranked)
    if (!TM.getDataSections() && WholePages(C.Object))
      GroupScore = SaturatingAdd(GroupScore, C.Score);

  bool Changed = false;
  unsigned TableID = 0;
  for (auto C : Ranked) {
    // Initialized padding costs image space but no zero-fill cycles. Whole
    // pages can lead BSS without leaving a gap between consecutive arrays.
    // Keep a one-loop hotness floor for standalone whole-page candidates.
    bool Whole = WholePages(C.Object);
    auto Kind = TargetLoweringObjectFile::getKindForGlobal(C.Object, TM);
    bool Promote = AutoPages &&
                   (!Kind.isBSS() || C.Score > (255 * 56) / 24 ||
                    (Whole && (C.Shared || std::max(GroupScore, C.Score) >= 32)));
    if (ReportPages)
      errs() << "V6CLANG page candidate: " << C.Object->getName()
             << " score=" << C.Score << (Promote ? " aligned" : "") << '\n';
    if (!Promote)
      continue;
    C.Object->setAlignment(Align(256));
    // Keep an unused function's aligned tables out of other functions'
    // images when the linker garbage-collects that function.
    if (!TM.getDataSections() && Kind.isReadOnly() && !Kind.isMergeableCString() &&
        !Kind.isMergeableConst())
      C.Object->setSection((".rodata.v6clang.page." + Twine(TableID++)).str());
    if (!TM.getDataSections() && Whole) {
      C.Object->removeFromParent();
      M.insertGlobalVariable(M.global_begin(), C.Object);
    }
    Changed = true;
  }
  return Changed;
}

bool V6ClangPagePlacement::runOnModule(Module &M) {
  bool Changed = (ReportPages || AutoPages) && alignCandidates(M, TM);
  if (TM.getDataSections())
    return Changed;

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
        return Changed;
      for (auto *Filler : Prefix) {
        Filler->removeFromParent();
        M.insertGlobalVariable(Filler);
      }
      return true;
    }
    if (A != Align(1))
      return Changed;
    Prefix.push_back(&GV);
    Bytes += M.getDataLayout().getTypeAllocSize(GV.getValueType());
  }
  return Changed;
}

ModulePass *llvm::createV6ClangPagePlacementPass(const TargetMachine &TM) {
  return new V6ClangPagePlacement(TM);
}
