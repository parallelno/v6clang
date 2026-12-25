//===-- V6ClangXchgOpt.cpp - Replace MOV pairs with XCHG --------------------===//
//
// Part of the V6CLANG backend for LLVM.
//
// Post-RA peephole: Detect sequences of MOVs that transfer DE↔HL and replace
// them with the much cheaper XCHG (4cc vs 16cc for two MOVs).
//
// Patterns detected:
//   MOV D, H; MOV E, L  → XCHG  (HL → DE, but also swaps DE → HL)
//   MOV H, D; MOV L, E  → XCHG  (DE → HL, but also swaps HL → DE)
//   MOV D, H; MOV E, L; MOV H, X; MOV L, Y → Only first pair to XCHG
//     if DE was dead before the sequence.
//
//===----------------------------------------------------------------------===//

#include "V6Clang.h"
#include "MCTargetDesc/V6ClangMCTargetDesc.h"
#include "V6ClangInstrInfo.h"
#include "llvm/CodeGen/LivePhysRegs.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/CodeGen/TargetInstrInfo.h"
#include "llvm/CodeGen/TargetSubtargetInfo.h"
#include "llvm/Support/CommandLine.h"

using namespace llvm;

#define DEBUG_TYPE "v6clang-xchg-opt"

static cl::opt<bool> DisableXchgOpt(
    "v6clang-disable-xchg-opt",
    cl::desc("Disable V6CLANG DE<->HL XCHG optimization"),
    cl::init(false), cl::Hidden);

namespace {

class V6ClangXchgOpt : public MachineFunctionPass {
public:
  static char ID;
  V6ClangXchgOpt() : MachineFunctionPass(ID) {}

  StringRef getPassName() const override {
    return "V6CLANG XCHG Optimization";
  }

  bool runOnMachineFunction(MachineFunction &MF) override;

private:
  bool tryXchg(MachineBasicBlock &MBB, MachineBasicBlock::iterator I);
};

} // end anonymous namespace

char V6ClangXchgOpt::ID = 0;
static RegisterPass<V6ClangXchgOpt> XchgPass(
  DEBUG_TYPE, "V6CLANG XCHG Optimization", false, false);

/// Check if MI is MOV rd, rs where rd and rs are the specified registers.
static bool isMovReg(const MachineInstr &MI, unsigned Dst, unsigned Src) {
  return MI.getOpcode() == V6Clang::MOVrr &&
         MI.getOperand(0).getReg() == Dst &&
         MI.getOperand(1).getReg() == Src;
}

/// Check if a physical register (or any alias) has a verifier-visible defined
/// value at iterator I in the given MBB. Backward scan from I toward block
/// start: the most recent event wins. An explicit def makes Reg readable; a
/// killed use or regmask clobber makes a later read invalid unless annotated
/// undef. If no event is seen, fall back to live-in status.
///
/// This is about MIR legality of XCHG's implicit reads, not about whether the
/// old value is semantically observable after the optimized sequence.
static bool isRegLiveBefore(MachineBasicBlock &MBB,
                            MachineBasicBlock::iterator I,
                            unsigned Reg,
                            const TargetRegisterInfo *TRI) {
  while (I != MBB.begin()) {
    --I;
    bool FoundDef = false, FoundClobber = false, FoundKilledUse = false;
    for (const MachineOperand &MO : I->operands()) {
      if (MO.isReg() && MO.isDef() && MO.getReg().isPhysical() &&
          TRI->regsOverlap(MO.getReg(), Reg))
        FoundDef = true;
      else if (MO.isReg() && MO.isUse() && MO.isKill() &&
               MO.getReg().isPhysical() && TRI->regsOverlap(MO.getReg(), Reg))
        FoundKilledUse = true;
      else if (MO.isRegMask() && MO.clobbersPhysReg(Reg))
        FoundClobber = true;
    }
    // Explicit def wins over regmask clobber within the same instruction.
    if (FoundDef)
      return true;
    if (FoundKilledUse)
      return false;
    if (FoundClobber)
      return false;
  }
  for (MCRegAliasIterator AI(Reg, TRI, /*IncludeSelf=*/true); AI.isValid();
       ++AI) {
    if (MBB.isLiveIn(*AI))
      return true;
  }
  return false;
}

/// Mark the implicit-use operand of XCHG for `Reg` as `undef` when it
/// wasn't proven live before the swap. This is a static annotation only —
/// it tells the MIR verifier we knowingly read a possibly-undefined value
/// that goes into a register proved dead after the swap. Codegen output
/// is unchanged.
static void markUndefIfNotLive(MachineInstr *XchgMI, MachineBasicBlock &MBB,
                               unsigned Reg, const TargetRegisterInfo *TRI) {
  // Scan up to (but not including) XCHG itself — its own implicit-def of Reg
  // must not be counted as a live definition of Reg before the swap.
  if (isRegLiveBefore(MBB, XchgMI->getIterator(), Reg, TRI))
    return;
  if (MachineOperand *MO = XchgMI->findRegisterUseOperand(Reg, /*isKill=*/false))
    MO->setIsUndef(true);
}

/// Check if a physical register is dead (not read) after iterator I.
/// Returns true if no instruction between I (exclusive) and the end of the
/// block reads Reg before an overlapping redef, and no successor has Reg as a
/// live-in.
///
/// For pair registers this answers whether the old pair value is dead. It is
/// not a general proof that both halves can be clobbered independently.
static bool isRegDeadAfter(MachineBasicBlock &MBB,
                           MachineBasicBlock::iterator I,
                           unsigned Reg,
                           const TargetRegisterInfo *TRI) {
  for (auto MI = std::next(I); MI != MBB.end(); ++MI) {
    bool usesReg = false, defsReg = false;
    for (const MachineOperand &MO : MI->operands()) {
      if (!MO.isReg() || !TRI->regsOverlap(MO.getReg(), Reg))
        continue;
      if (MO.isUse() && !MO.isUndef())
        usesReg = true;
      if (MO.isDef())
        defsReg = true;
    }
    if (usesReg)
      return false; // Read before redefined → live
    if (defsReg)
      return true;  // Redefined before read → dead
  }
  // Reached end of block: check if any successor needs Reg.
  for (MachineBasicBlock *Succ : MBB.successors()) {
    for (MCRegAliasIterator AI(Reg, TRI, /*IncludeSelf=*/true); AI.isValid();
         ++AI) {
      if (Succ->isLiveIn(*AI))
        return false;
    }
  }
  return true;
}

bool V6ClangXchgOpt::tryXchg(MachineBasicBlock &MBB,
                           MachineBasicBlock::iterator I) {
  MachineInstr &First = *I;
  auto Next = std::next(I);
  if (Next == MBB.end())
    return false;
  MachineInstr &Second = *Next;

  const TargetInstrInfo &TII = *MBB.getParent()->getSubtarget().getInstrInfo();
  const TargetRegisterInfo *TRI =
      MBB.getParent()->getSubtarget().getRegisterInfo();

  // XCHG swaps DE↔HL. Both pairs must be live (defined) before the swap.
  // If the "other" pair isn't live, XCHG would read an undefined register.

  // O33: dropped isRegLiveBefore() — if HL/DE is dead after, the swap's
  // side-effect into the other pair is harmless even when undefined.
  // Pattern 1: MOV D, H; MOV E, L → XCHG  (copies HL→DE, but also DE→HL)
  if (isMovReg(First, V6Clang::D, V6Clang::H) && isMovReg(Second, V6Clang::E, V6Clang::L)) {
    if (!isRegDeadAfter(MBB, Next, V6Clang::HL, TRI))
      return false; // HL is live after → XCHG would corrupt it
    MachineInstr *XchgMI =
        BuildMI(MBB, First, First.getDebugLoc(), TII.get(V6Clang::XCHG));
    // DE is the "other" pair: its value is unobserved post-swap (HL is dead).
    // If DE wasn't defined before, annotate the implicit use as undef so
    // -verify-machineinstrs is satisfied.
    markUndefIfNotLive(XchgMI, MBB, V6Clang::DE, TRI);
    First.eraseFromParent();
    Second.eraseFromParent();
    return true;
  }

  // Pattern 2: MOV H, D; MOV L, E → XCHG  (copies DE→HL, but also HL→DE)
  if (isMovReg(First, V6Clang::H, V6Clang::D) && isMovReg(Second, V6Clang::L, V6Clang::E)) {
    if (!isRegDeadAfter(MBB, Next, V6Clang::DE, TRI))
      return false; // DE is live after → XCHG would corrupt it
    MachineInstr *XchgMI =
        BuildMI(MBB, First, First.getDebugLoc(), TII.get(V6Clang::XCHG));
    markUndefIfNotLive(XchgMI, MBB, V6Clang::HL, TRI);
    First.eraseFromParent();
    Second.eraseFromParent();
    return true;
  }

  // Pattern 3: MOV E, L; MOV D, H → XCHG (reversed order, same as pattern 1)
  if (isMovReg(First, V6Clang::E, V6Clang::L) && isMovReg(Second, V6Clang::D, V6Clang::H)) {
    if (!isRegDeadAfter(MBB, Next, V6Clang::HL, TRI))
      return false; // HL is live after → XCHG would corrupt it
    MachineInstr *XchgMI =
        BuildMI(MBB, First, First.getDebugLoc(), TII.get(V6Clang::XCHG));
    markUndefIfNotLive(XchgMI, MBB, V6Clang::DE, TRI);
    First.eraseFromParent();
    Second.eraseFromParent();
    return true;
  }

  // Pattern 4: MOV L, E; MOV H, D → XCHG (reversed order, same as pattern 2)
  if (isMovReg(First, V6Clang::L, V6Clang::E) && isMovReg(Second, V6Clang::H, V6Clang::D)) {
    if (!isRegDeadAfter(MBB, Next, V6Clang::DE, TRI))
      return false; // DE is live after → XCHG would corrupt it
    MachineInstr *XchgMI =
        BuildMI(MBB, First, First.getDebugLoc(), TII.get(V6Clang::XCHG));
    markUndefIfNotLive(XchgMI, MBB, V6Clang::HL, TRI);
    First.eraseFromParent();
    Second.eraseFromParent();
    return true;
  }

  return false;
}

static bool movableRegisterOp(const MachineInstr &Instr) {
  return !Instr.isBundled() && !Instr.getFlags() && !Instr.getPostInstrSymbol() &&
         (!Instr.getPreInstrSymbol() ||
          ((Instr.getOpcode() == V6Clang::LXI || Instr.getOpcode() == V6Clang::MVIr) &&
           Instr.getOperand(1).getTargetFlags() == V6ClangII::MO_PATCH_IMM));
}

static bool placeReloads(MachineBasicBlock &Block,
                         MachineBasicBlock::iterator Swap) {
  using namespace V6Clang;
  if (!movableRegisterOp(*Swap) || Swap == Block.begin())
    return false;
  auto Second = std::prev(Swap);
  if (Second == Block.begin() || !movableRegisterOp(*Second))
    return false;
  auto First = std::prev(Second);
  if (!movableRegisterOp(*First))
    return false;
  if (First->getOpcode() == LXI && Second->getOpcode() == LXI) {
    auto &Left = First->getOperand(0);
    auto &Right = Second->getOperand(0);
    if (!((Left.getReg() == HL && Right.getReg() == DE) ||
          (Left.getReg() == DE && Right.getReg() == HL)))
      return false;
    Register Original = Left.getReg();
    Left.setReg(Right.getReg());
    Right.setReg(Original);
    Swap->eraseFromParent();
    return true;
  }
  if (First == Block.begin() || First->getOpcode() != MVIr ||
      First->getOperand(0).getReg() != H || Second->getOpcode() != MOVrr ||
      Second->getOperand(0).getReg() != L || Second->getOperand(1).isUndef())
    return false;
  auto Byte = std::prev(First);
  Register Source = Second->getOperand(1).getReg();
  if ((Source != C && Source != B) || Byte->getOpcode() != MVIr ||
      Byte->getOperand(0).getReg() != Source || !movableRegisterOp(*Byte))
    return false;
  auto Copy = std::next(Swap);
  for (unsigned Opcode : {LHLD, DAD, SHLD}) {
    if (Copy == Block.end() || Copy->getOpcode() != Opcode ||
        !movableRegisterOp(*Copy) || (Opcode == DAD && Copy->getOperand(0).getReg() != DE))
      return false;
    ++Copy;
  }
  auto &MF = *Block.getParent();
  if (Copy == Block.end() || !isMovReg(*Copy, A, Source) ||
      !movableRegisterOp(*Copy) || !MF.getRegInfo().tracksLiveness())
    return false;
  LivePhysRegs Live(*MF.getSubtarget().getRegisterInfo());
  Live.addLiveOuts(Block);
  for (auto Pos = Block.end(); Pos != std::next(Copy); )
    Live.stepBackward(*--Pos);
  if (!Live.available(MF.getRegInfo(), Source))
    return false;
  Byte->getOperand(0).setReg(A);
  First->getOperand(0).setReg(D);
  Second->getOperand(0).setReg(E);
  Second->getOperand(1).setReg(A);
  Copy->eraseFromParent();
  Swap->eraseFromParent();
  return true;
}

static bool foldExchangeRegion(MachineBasicBlock &Block,
                               MachineBasicBlock::iterator First) {
  using namespace V6Clang;
  if (!movableRegisterOp(*First))
    return false;
  auto Last = std::next(First);
  for (unsigned Count = 0; Last != Block.end() && Count <= 16; ++Count, ++Last) {
    if (!movableRegisterOp(*Last))
      return false;
    if (Last->getOpcode() == LXI && Last->getOperand(0).getReg() == BC)
      continue;
    if (Last->getOpcode() == XCHG)
      break;
    if (Last->getOpcode() != MOVrr && Last->getOpcode() != XRAr)
      return false;
  }
  if (Last == Block.end() || Last->getOpcode() != XCHG || !movableRegisterOp(*Last))
    return false;
  auto Exchange = [](Register Reg) -> Register {
    switch (Reg.id()) {
    case D: return H;
    case E: return L;
    case H: return D;
    case L: return E;
    default: return Reg;
    }
  };
  for (auto Pos = std::next(First); Pos != Last; ++Pos)
    for (auto &Operand : Pos->explicit_operands())
      if (Operand.isReg())
        Operand.setReg(Exchange(Operand.getReg()));
  Last->eraseFromParent();
  First->eraseFromParent();
  return true;
}

static bool foldSavedIndex(MachineBasicBlock &Block,
                           MachineBasicBlock::iterator First) {
  using namespace V6Clang;
  auto Next = First;
  auto Take = [&](unsigned Opcode, unsigned Operands) -> MachineInstr * {
    if (Next == Block.end() || Next->getOpcode() != Opcode || Next->isBundled() ||
        Next->getFlags() || Next->getPreInstrSymbol() || Next->getPostInstrSymbol() ||
        Next->getNumOperands() != Operands || !Next->memoperands_empty() ||
        llvm::any_of(Next->operands(), [](const MachineOperand &Op) {
          return Op.isReg() && Op.isUse() && Op.isUndef();
        }))
      return nullptr;
    return &*Next++;
  };
  auto *High = Take(MOVrr, 2);
  auto *Low = Take(MOVrr, 2);
  if (!High || !Low || !isMovReg(*High, H, B) || !isMovReg(*Low, L, C))
    return false;
  auto *Base = Take(LXI, 2);
  auto *Save = Take(PUSH, 3);
  auto *Zero = Take(MVIr, 2);
  auto *Index = Take(MOVrr, 2);
  auto *Add = Take(DAD, 4);
  if (!Base || Base->getOperand(0).getReg() != BC ||
      !Save || Save->getOperand(0).getReg() != HL ||
      !Zero || Zero->getOperand(0).getReg() != H ||
      !Zero->getOperand(1).isImm() || Zero->getOperand(1).getTargetFlags() ||
      Zero->getOperand(1).getImm() != 0 || !Index || !isMovReg(*Index, L, E) ||
      !Add || Add->getOperand(0).getReg() != BC || !Take(XCHG, 4))
    return false;
  auto *Restore = Take(POP, 3);
  auto *BackHigh = Take(MOVrr, 2);
  auto *BackLow = Take(MOVrr, 2);
  if (!Restore || Restore->getOperand(0).getReg() != HL ||
      !BackHigh || !BackLow || !isMovReg(*BackHigh, B, H) || !isMovReg(*BackLow, C, L) ||
      Next == Block.end() || Next->getOpcode() != LXI || Next->isBundled() ||
      Next->getNumOperands() != 2 || Next->getOperand(0).getReg() != HL)
    return false;

  Base->getOperand(0).setReg(HL);
  Zero->getOperand(0).setReg(D);
  Add->getOperand(0).setReg(DE);
  for (auto *Copy : {High, Low, Save, Index, Restore, BackHigh, BackLow})
    Copy->eraseFromParent();
  return true;
}

static bool foldSavedAdd(MachineBasicBlock &Block,
                         MachineBasicBlock::iterator First) {
  using namespace V6Clang;
  auto Next = First;
  auto Take = [&](unsigned Opcode) -> MachineInstr * {
    if (Next == Block.end() || Next->getOpcode() != Opcode || Next->isBundled() ||
        Next->getFlags() || Next->getPreInstrSymbol() || Next->getPostInstrSymbol())
      return nullptr;
    return &*Next++;
  };
  if (!Take(XCHG) || llvm::any_of(First->operands(), [](const MachineOperand &Op) {
        return Op.isReg() && Op.isUse() && Op.isUndef();
      }))
    return false;
  auto *Save = Take(PUSH);
  if (!Save || Save->getOperand(0).getReg() != HL || !Save->memoperands_empty())
    return false;
  auto *Add = Take(DAD);
  auto *High = Take(MOVrr);
  auto *Low = Take(MOVrr);
  if (!Add || Add->getOperand(0).getReg() != DE || Add->getOperand(0).isUndef() ||
      !High || !Low ||
      !isMovReg(*High, B, H) || !isMovReg(*Low, C, L))
    return false;
  if (auto *CopyLow = Take(MOVrr)) {
    auto *CopyHigh = Take(MOVrr);
    if (!isMovReg(*CopyLow, L, C) || !CopyHigh || !isMovReg(*CopyHigh, H, B))
      return false;
  }
  if (auto *Store = Take(SHLD)) {
    const auto &Address = Store->getOperand(1);
    if (!Address.isMCSymbol() ||
      Address.getTargetFlags() != V6ClangII::MO_PATCH_IMM)
      return false;
  }
  auto *Restore = Take(POP);
  auto *Swap = Take(XCHG);
  if (!Restore || Restore->getOperand(0).getReg() != HL ||
      !Restore->memoperands_empty() || !Swap || !Take(LHLD))
    return false;
  Swap->eraseFromParent();
  Restore->eraseFromParent();
  Save->eraseFromParent();
  First->eraseFromParent();
  return true;
}

bool V6ClangXchgOpt::runOnMachineFunction(MachineFunction &MF) {
  if (DisableXchgOpt)
    return false;

  bool Changed = false;

  for (MachineBasicBlock &MBB : MF) {
    for (auto I = MBB.begin(), E = MBB.end(); I != E; ) {
      if (tryXchg(MBB, I)) {
        // tryXchg erased two instructions and inserted XCHG before them.
        // Iterator I is now invalid. Restart from beginning of block
        // (safe since XCHG can't form another pattern).
        I = MBB.begin();
        Changed = true;
      } else {
        ++I;
      }
    }

    bool FoldedStep = false;
    // Cancel adjacent XCHG pairs that tryXchg may have created by placing
    // a new XCHG next to an existing one.  XCHG; XCHG = no-op (O44).
    for (auto I = MBB.begin(), E = MBB.end(); I != E; ) {
      if (I->getOpcode() == V6Clang::MOVrr && foldSavedIndex(MBB, I)) {
        I = MBB.begin();
        FoldedStep = Changed = true;
        continue;
      }
      if (I->getOpcode() != V6Clang::XCHG) {
        ++I;
        continue;
      }
      auto J = std::next(I);
        if (placeReloads(MBB, I) ||
          (J != E && (J->getOpcode() == V6Clang::MOVrr ||
                J->getOpcode() == V6Clang::LXI) && foldExchangeRegion(MBB, I))) {
        I = MBB.begin();
        FoldedStep = Changed = true;
        continue;
      }
      if (J != E && J->getOpcode() == V6Clang::PUSH && foldSavedAdd(MBB, I)) {
        I = MBB.begin();
        FoldedStep = Changed = true;
        continue;
      }
      if (J != E && (J->getOpcode() == V6Clang::INX || J->getOpcode() == V6Clang::DCX)) {
        auto Last = J;
        auto Plain = [](const MachineInstr &MI) {
          return !MI.isBundled() && !MI.getFlags() && !MI.getPreInstrSymbol() &&
                 !MI.getPostInstrSymbol();
        };
        Register Pair = J->getOperand(0).getReg();
        while (Last != E && Last->getOpcode() == J->getOpcode() && Plain(*Last) &&
               Last->getOperand(0).getReg() == Pair && Last->getOperand(1).getReg() == Pair)
          ++Last;
        if (Last != E && Last->getOpcode() == V6Clang::XCHG &&
            (Pair == V6Clang::DE || Pair == V6Clang::HL) &&
            Plain(*I) && Plain(*Last)) {
          Register Other = Pair == V6Clang::DE ? V6Clang::HL : V6Clang::DE;
          for (auto Step = J; Step != Last; ++Step) {
            Step->getOperand(0).setReg(Other);
            Step->getOperand(1).setReg(Other);
          }
          MBB.erase(Last);
          I = MBB.erase(I);
          FoldedStep = Changed = true;
          continue;
        }
      }
      while (J != E && J->isDebugInstr())
        ++J;
      if (J != E && J->getOpcode() == V6Clang::XCHG) {
        MBB.erase(J);
        I = MBB.erase(I);
        Changed = true;
        continue;
      }
      ++I;
    }
    if (FoldedStep)
      recomputeLivenessFlags(MBB);
  }

  return Changed;
}

FunctionPass *llvm::createV6ClangXchgOptPass() {
  return new V6ClangXchgOpt();
}
