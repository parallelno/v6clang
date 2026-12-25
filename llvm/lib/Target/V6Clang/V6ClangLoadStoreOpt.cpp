//===-- V6ClangLoadStoreOpt.cpp - V6CLANG Load/Store Optimizations ----------------===//
//
// Part of the V6CLANG backend for LLVM.
//
// Post-RA pass for load/store optimizations:
//
// 1. Sequential HL Address Reuse (LXI -> INX/DCX folding):
//    Track the abstract value held by HL across each MBB. When a new
//    LXI H, X is seen and HL already holds X +/- Delta, replace the LXI
//    with |Delta| copies of INX H / DCX H (or drop entirely on Delta=0).
//    The tracker recognizes plain immediates, GlobalAddress + offset,
//    ExternalSymbol + offset, and BlockAddress + offset.
//    Permitted "gap" instructions (LDA, STA, MVI A, immediate ALU, IN,
//    OUT, MOV between non-H/L registers, etc.) leave HL untouched, so
//    they do not reset the tracker; any def of H/L/HL or call clobber
//    resets it. Delta threshold is gated by the dual cost model:
//      Speed (-O2/-O3): Delta=1 only      (8cc < 12cc, strict win)
//      Balanced (-O1):  Delta<=2          (16cc/2B vs 12cc/3B, neutral)
//      Size (-Os/-Oz):  Delta<=3          (24cc/3B vs 12cc/3B, size tie)
//
// 2. Remove overwritten HL constants and private patched-slot reloads.
//
//===----------------------------------------------------------------------===//

#include "V6Clang.h"
#include "MCTargetDesc/V6ClangMCTargetDesc.h"
#include "V6ClangInstrCost.h"
#include "V6ClangInstrInfo.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/CodeGen/LivePhysRegs.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/TargetInstrInfo.h"
#include "llvm/CodeGen/TargetSubtargetInfo.h"
#include "llvm/IR/GlobalValue.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/MathExtras.h"

#include <cstdlib>

using namespace llvm;

#define DEBUG_TYPE "v6clang-loadstore-opt"

static cl::opt<bool> DisableLoadStoreOpt(
    "v6clang-disable-loadstore-opt",
    cl::desc("Disable V6CLANG load/store merge optimizations"),
    cl::init(false), cl::Hidden);

namespace {

/// Abstract value of HL within a single basic block.
struct HLAddr {
  enum class Kind : uint8_t { Unknown, Imm, GA, ES, BA };
  Kind K = Kind::Unknown;
  int64_t Offset = 0;
  const GlobalValue *GV = nullptr;
  const char *Sym = nullptr;          // for ES (interned)
  const BlockAddress *BAv = nullptr;  // for BA
  unsigned char TF = 0;               // target flags

  bool isKnown() const { return K != Kind::Unknown; }
  void reset() { *this = HLAddr(); }

  /// Build from an LXI HL, X instruction (returns Unknown if it cannot
  /// be tracked, e.g. unsupported operand kind or non-HL destination).
  static HLAddr fromLXI(const MachineInstr &MI);

  /// Two HLAddrs share the same symbolic base (kind + symbol identity +
  /// target-flags). Both must be known.
  bool sameBase(const HLAddr &O) const {
    if (K != O.K || TF != O.TF) return false;
    switch (K) {
    case Kind::Imm: return true;
    case Kind::GA:  return GV == O.GV;
    case Kind::ES:  return Sym == O.Sym;
    case Kind::BA:  return BAv == O.BAv;
    case Kind::Unknown: return false;
    }
    return false;
  }

  /// If known and same base as O (also known), set Delta = O.Offset - this.Offset.
  bool tryDelta(const HLAddr &O, int64_t &Delta) const {
    if (!isKnown() || !O.isKnown() || !sameBase(O)) return false;
    Delta = O.Offset - Offset;
    return true;
  }

  /// Saturating bump (clears to Unknown on extreme magnitudes).
  void bump(int64_t D) {
    if (!isKnown()) return;
    // Conservative guard — INX/DCX delta is always +/-1, so overflow
    // is not a real concern; this just avoids wraparound surprises if
    // a caller passes something larger.
    if (Offset > (INT64_MAX >> 1) || Offset < (INT64_MIN >> 1)) {
      reset();
      return;
    }
    Offset += D;
  }
};

class V6ClangLoadStoreOpt : public MachineFunctionPass {
public:
  static char ID;
  V6ClangLoadStoreOpt() : MachineFunctionPass(ID) {}

  StringRef getPassName() const override {
    return "V6CLANG Load/Store Optimization";
  }

  bool runOnMachineFunction(MachineFunction &MF) override;

private:
  bool foldHLChain(MachineBasicBlock &MBB, unsigned MaxDelta);
  bool eliminateOverwrittenLoads(MachineBasicBlock &MBB);

  /// Compute the maximum |Delta| for which an LXI replacement is
  /// considered profitable, based on optimization mode.
  static unsigned getMaxDelta(const MachineFunction &MF) {
    switch (getV6ClangOptMode(MF)) {
    case V6ClangOptMode::Speed:    return 1;
    case V6ClangOptMode::Balanced: return 2;
    case V6ClangOptMode::Size:     return 3;
    }
    return 1;
  }

  /// True if MI defines or clobbers any part of HL — explicit defs,
  /// implicit defs, sub-register defs (H/L), or a RegMask covering HL.
  static bool clobbersHL(const MachineInstr &MI);

  /// True if MI is INX HL.
  static bool isINX_HL(const MachineInstr &MI) {
    return MI.getOpcode() == V6Clang::INX && MI.getNumOperands() >= 1 &&
           MI.getOperand(0).isReg() && MI.getOperand(0).getReg() == V6Clang::HL;
  }

  /// True if MI is DCX HL.
  static bool isDCX_HL(const MachineInstr &MI) {
    return MI.getOpcode() == V6Clang::DCX && MI.getNumOperands() >= 1 &&
           MI.getOperand(0).isReg() && MI.getOperand(0).getReg() == V6Clang::HL;
  }

};

} // end anonymous namespace

char V6ClangLoadStoreOpt::ID = 0;
static RegisterPass<V6ClangLoadStoreOpt> LoadStorePass(
  DEBUG_TYPE, "V6CLANG Load/Store Optimization", false, false);

HLAddr HLAddr::fromLXI(const MachineInstr &MI) {
  HLAddr A;
  if (MI.getOpcode() != V6Clang::LXI) return A;
  if (MI.getNumOperands() < 2) return A;
  if (!MI.getOperand(0).isReg() || MI.getOperand(0).getReg() != V6Clang::HL)
    return A;
  const MachineOperand &Op = MI.getOperand(1);
  A.TF = Op.getTargetFlags();
  if (Op.isImm()) {
    A.K = Kind::Imm;
    A.Offset = Op.getImm();
    return A;
  }
  if (Op.isGlobal()) {
    A.K = Kind::GA;
    A.GV = Op.getGlobal();
    A.Offset = Op.getOffset();
    return A;
  }
  if (Op.isSymbol()) {
    A.K = Kind::ES;
    A.Sym = Op.getSymbolName();
    A.Offset = Op.getOffset();
    return A;
  }
  if (Op.isBlockAddress()) {
    A.K = Kind::BA;
    A.BAv = Op.getBlockAddress();
    A.Offset = Op.getOffset();
    return A;
  }
  return A; // Unknown for MCSymbol, JumpTableIndex, etc.
}

bool V6ClangLoadStoreOpt::clobbersHL(const MachineInstr &MI) {
  for (const MachineOperand &MO : MI.operands()) {
    if (MO.isRegMask()) {
      if (MO.clobbersPhysReg(V6Clang::HL) ||
          MO.clobbersPhysReg(V6Clang::H)  ||
          MO.clobbersPhysReg(V6Clang::L))
        return true;
      continue;
    }
    if (!MO.isReg() || !MO.isDef()) continue;
    Register R = MO.getReg();
    if (R == V6Clang::HL || R == V6Clang::H || R == V6Clang::L) return true;
  }
  return false;
}

static bool cursorBarrier(const MachineInstr &MI) {
  return MI.isBundled() || MI.isInlineAsm() || MI.isCall() || MI.isTerminator() ||
         MI.isPosition() || MI.getPreInstrSymbol() || MI.getPostInstrSymbol() ||
         llvm::any_of(MI.operands(), [](const MachineOperand &Op) {
           return Op.isRegMask() || (!Op.isReg() && Op.getTargetFlags());
         });
}

static bool carryOverwritten(MachineBasicBlock::iterator Pos,
                             const TargetRegisterInfo *TRI) {
  auto End = Pos->getParent()->end();
  for (++Pos; Pos != End; ++Pos) {
    if (Pos->isTerminator() || Pos->isCall() || Pos->isInlineAsm() || Pos->isBundled() ||
        Pos->readsRegister(V6Clang::FLAGS, TRI))
      return false;
    switch (Pos->getOpcode()) {
    case V6Clang::DAD:
    case V6Clang::ADDr:
    case V6Clang::ADI:
    case V6Clang::SUBr:
    case V6Clang::CMPr:
    case V6Clang::ANI:
    case V6Clang::ORAr:
    case V6Clang::XRAr:
      return true;
    }
  }
  return false;
}

static bool foldPrivateCursorSave(MachineBasicBlock &Block,
                                  const DenseMap<const MCSymbol *, unsigned> &Refs) {
  using namespace V6Clang;
  if (Refs.empty())
    return false;
  const auto &TRI = *Block.getParent()->getSubtarget().getRegisterInfo();
  auto Plain = [](const MachineInstr &MI) {
    return !MI.isBundled() && !MI.getFlags() && !MI.getPreInstrSymbol() &&
           !MI.getPostInstrSymbol() && MI.memoperands_empty() && MI.getNumOperands() == 2;
  };
  auto StepHL = [&](const MachineInstr &MI, unsigned Op) {
    return MI.getOpcode() == Op && Plain(MI) && MI.getOperand(0).getReg() == HL &&
           MI.getOperand(1).getReg() == HL && !MI.getOperand(1).isUndef();
  };
  bool Changed = false;
  for (auto Pos = Block.begin(); Pos != Block.end();) {
    auto Step = Pos++;
    if ((!StepHL(*Step, INX) && !StepHL(*Step, DCX)) || Pos == Block.end() ||
        Pos->getOpcode() != SHLD || !Plain(*Pos) || Pos->getOperand(0).getReg() != HL ||
        Pos->getOperand(0).isUndef() || !Pos->getOperand(1).isMCSymbol() ||
        Pos->getOperand(1).getTargetFlags() != V6ClangII::MO_PATCH_IMM)
      continue;
    auto *Slot = Pos->getOperand(1).getMCSymbol();
    auto Restore = std::next(Pos);
    if (Refs.lookup(Slot) != 1 || Restore == Block.end() ||
        !StepHL(*Restore, Step->getOpcode() == INX ? DCX : INX))
      continue;
    auto Load = std::next(Restore);
    while (Load != Block.end() && Load->getOpcode() == MOVrr && Plain(*Load) &&
           !Load->modifiesRegister(HL, &TRI))
      ++Load;
    if (Load == Block.end() || Load->getOpcode() != LXI || Load->isBundled() ||
        Load->getFlags() || Load->getPreInstrSymbol() != Slot || Load->getPostInstrSymbol() ||
        Load->getNumOperands() != 2 || Load->getOperand(0).getReg() != HL ||
        !Load->getOperand(1).isImm() ||
        Load->getOperand(1).getTargetFlags() != V6ClangII::MO_PATCH_IMM)
      continue;
    Block.splice(Load, &Block, Step);
    Block.erase(Pos);
    Block.erase(Restore);
    Pos = Block.erase(Load);
    Changed = true;
  }
  return Changed;
}

static bool foldDynamicCursor(MachineBasicBlock &MBB) {
  const auto &ST = MBB.getParent()->getSubtarget();
  const auto *TRI = ST.getRegisterInfo();
  const auto *TII = ST.getInstrInfo();
  auto Mode = getV6ClangOptMode(*MBB.getParent());
  Register Base;
  Register Stride;
  int StrideValue = 0;
  int Offset = 0;
  bool Changed = false;
  for (auto It = MBB.begin(); It != MBB.end();) {
    auto Current = It++;
    auto &MI = *Current;
    if (cursorBarrier(MI)) {
      Base = Register();
      Stride = Register();
      continue;
    }
    if (Stride && MI.modifiesRegister(Stride, TRI))
      Stride = Register();
    if (MI.getOpcode() == V6Clang::LXI && MI.getOperand(1).isImm()) {
      Register Dest = MI.getOperand(0).getReg();
      if (Dest == V6Clang::BC || Dest == V6Clang::DE) {
        Stride = Dest;
        StrideValue = int16_t(MI.getOperand(1).getImm());
      }
    }
    if (It != MBB.end() && !cursorBarrier(*It)) {
      if ((MI.getOpcode() == V6Clang::DCX || MI.getOpcode() == V6Clang::INX) &&
          !MI.getFlags() && MI.getOperand(0).getReg() != V6Clang::SP &&
          MI.getNumOperands() == 2 && !MI.getOperand(1).isUndef()) {
        Register Pair = MI.getOperand(0).getReg();
        unsigned Inverse = MI.getOpcode() == V6Clang::DCX ? V6Clang::INX
                                                         : V6Clang::DCX;
        auto Undo = It;
        if (It->getOpcode() == V6Clang::LXI && !It->getFlags() &&
            It->getOperand(0).getReg() != V6Clang::SP &&
            !It->readsRegister(Pair, TRI) && !It->modifiesRegister(Pair, TRI))
          ++Undo;
        if (Undo != MBB.end() && Undo->getOpcode() == Inverse &&
            !cursorBarrier(*Undo) && !Undo->getFlags() &&
            Undo->getNumOperands() == 2 && !Undo->getOperand(1).isUndef() &&
            Undo->getOperand(0).getReg() == Pair) {
          if (Undo == It)
            ++It;
          Undo->eraseFromParent();
          Current->eraseFromParent();
          Changed = true;
          continue;
        }
      }
      Register Source;
      int Target = 0;
      bool Add = MI.getOpcode() == V6Clang::LXI &&
                 MI.getOperand(0).getReg() == V6Clang::HL &&
                 MI.getOperand(1).isImm() && !MI.getOperand(1).getTargetFlags() &&
                 It->getOpcode() == V6Clang::DAD;
      if (Add) {
        Source = It->getOperand(0).getReg();
        Target = int16_t(MI.getOperand(1).getImm());
      } else if (MI.getOpcode() == V6Clang::MOVrr && It->getOpcode() == V6Clang::MOVrr) {
        auto IsCopy = [&](Register High, Register Low) {
          auto Matches = [](const MachineInstr &Move, Register Dest, Register Src) {
            return Move.getOperand(0).getReg() == Dest && Move.getOperand(1).getReg() == Src;
          };
          return (Matches(MI, V6Clang::H, High) && Matches(*It, V6Clang::L, Low)) ||
                 (Matches(MI, V6Clang::L, Low) && Matches(*It, V6Clang::H, High));
        };
        if (IsCopy(V6Clang::D, V6Clang::E))
          Source = V6Clang::DE;
        else if (IsCopy(V6Clang::B, V6Clang::C))
          Source = V6Clang::BC;
      }
      if (Source == V6Clang::BC || Source == V6Clang::DE) {
        int Delta = int16_t(Target - Offset);
        int Steps = std::abs(Delta);
        auto Rebuild = Add ? V6ClangCost::LXI + V6ClangCost::DAD
                           : V6ClangCost::MOVrr * 2;
        auto Walk = V6ClangCost::INX * Steps;
        bool UseStride = Add && Stride && Stride != Base &&
                         StrideValue == Delta &&
                         V6ClangCost::DAD.isCheaperThan(Walk, Mode);
        if (Source == Base && (UseStride || Walk.isCheaperThan(Rebuild, Mode)) &&
            (!Add || carryOverwritten(It, TRI))) {
          unsigned Op = Delta < 0 ? V6Clang::DCX : V6Clang::INX;
          if (UseStride) {
            BuildMI(MBB, Current, MI.getDebugLoc(), TII->get(V6Clang::DAD))
                .addReg(Stride);
          } else {
            if (Steps == 1 && Current != MBB.begin() &&
                std::next(It) != MBB.end() && std::next(It, 2) != MBB.end()) {
              auto Save = std::prev(Current);
              auto Store = std::next(It);
              auto Restore = std::next(Store);
              auto Plain = [](const MachineInstr &Inst) {
                return !Inst.isBundled() && !Inst.getFlags() &&
                       !Inst.getPreInstrSymbol() && !Inst.getPostInstrSymbol();
              };
              if (Save->getOpcode() == V6Clang::PUSH &&
                  Save->getOperand(0).getReg() == V6Clang::HL &&
                  Store->getOpcode() == V6Clang::SHLD &&
                  Store->getOperand(1).isMCSymbol() &&
                  Store->getOperand(1).getTargetFlags() == V6ClangII::MO_PATCH_IMM &&
                  Restore->getOpcode() == V6Clang::POP &&
                  Restore->getOperand(0).getReg() == V6Clang::HL &&
                  Plain(*Save) && Plain(*Store) && Plain(*Restore)) {
                unsigned Undo = Delta < 0 ? V6Clang::INX : V6Clang::DCX;
                BuildMI(MBB, Restore, Restore->getDebugLoc(), TII->get(Undo),
                        V6Clang::HL).addReg(V6Clang::HL);
                Restore->eraseFromParent();
                Save->eraseFromParent();
              }
            }
            for (int Step = 0; Step < Steps; ++Step)
              BuildMI(MBB, Current, MI.getDebugLoc(), TII->get(Op), V6Clang::HL)
                  .addReg(V6Clang::HL);
          }
          Current->eraseFromParent();
          (It++)->eraseFromParent();
          Changed = true;
        } else {
          ++It;
        }
        Base = Source;
        Offset = Target;
        continue;
      }
    }
    if (!Base)
      continue;
    if (MI.getOpcode() == V6Clang::INX || MI.getOpcode() == V6Clang::DCX) {
      Register Pair = MI.getOperand(0).getReg();
      int Step = MI.getOpcode() == V6Clang::INX ? 1 : -1;
      Offset = int16_t(Offset + (Pair == V6Clang::HL ? Step : Pair == Base ? -Step : 0));
    } else if (MI.getOpcode() == V6Clang::XCHG && Base == V6Clang::DE) {
      Offset = -Offset;
    } else if (MI.modifiesRegister(Base, TRI) || MI.modifiesRegister(V6Clang::HL, TRI)) {
      Base = Register();
    }
  }
  return Changed;
}

bool V6ClangLoadStoreOpt::foldHLChain(MachineBasicBlock &MBB, unsigned MaxDelta) {
  bool Changed = false;
  const TargetInstrInfo &TII = *MBB.getParent()->getSubtarget().getInstrInfo();

  HLAddr State;

  for (auto I = MBB.begin(), E = MBB.end(); I != E; ) {
    MachineInstr &MI = *I;

    // A labelled LXI may itself be writable spill storage, not a constant.
    if (MI.isBundled() || MI.isInlineAsm() || MI.isCall() ||
        MI.getPreInstrSymbol() || MI.getPostInstrSymbol() ||
        (MI.getOpcode() == V6Clang::LXI && MI.getOperand(1).getTargetFlags())) {
      State.reset();
      ++I;
      continue;
    }

    // INX HL / DCX HL — bump tracker, leave instruction.
    if (isINX_HL(MI)) {
      if (State.isKnown()) State.bump(+1);
      ++I;
      continue;
    }
    if (isDCX_HL(MI)) {
      if (State.isKnown()) State.bump(-1);
      ++I;
      continue;
    }

    // LXI HL, X — try to fold against the running State.
    if (MI.getOpcode() == V6Clang::LXI && MI.getOperand(0).isReg() &&
        MI.getOperand(0).getReg() == V6Clang::HL && !MI.isBundled()) {
      HLAddr New = HLAddr::fromLXI(MI);
      int64_t Delta = 0;
      if (State.isKnown() && New.isKnown() && State.tryDelta(New, Delta)) {
        if (Delta == 0) {
          // HL already holds the desired value — drop the LXI entirely.
          auto ToErase = I++;
          ToErase->eraseFromParent();
          Changed = true;
          continue;
        }
        uint64_t Abs = (uint64_t)std::abs(Delta);
        if (Abs <= (uint64_t)MaxDelta) {
          unsigned Opc = Delta > 0 ? V6Clang::INX : V6Clang::DCX;
          DebugLoc DL = MI.getDebugLoc();
          for (uint64_t k = 0; k < Abs; ++k) {
            BuildMI(MBB, MI, DL, TII.get(Opc), V6Clang::HL).addReg(V6Clang::HL);
          }
          auto ToErase = I++;
          ToErase->eraseFromParent();
          State = New;
          Changed = true;
          continue;
        }
      }
      State = New;
      ++I;
      continue;
    }

    if (clobbersHL(MI))
      State.reset();

    ++I;
  }

  return Changed;
}

// Track only locally proven overwrites, not inferred dead live-outs. A write
// to L alone does not kill H; a read-modify-write consumes the old value.
bool V6ClangLoadStoreOpt::eliminateOverwrittenLoads(MachineBasicBlock &MBB) {
  const auto *TRI = MBB.getParent()->getSubtarget().getRegisterInfo();
  bool Changed = false;
  bool DeadA = false, DeadH = false, DeadL = false;
  for (MachineInstr &MI : llvm::make_early_inc_range(llvm::reverse(MBB))) {
    if (MI.isDebugInstr())
      continue;
    unsigned Op = MI.getOpcode();
    if (MI.isBundled() || MI.isCall() || MI.isTerminator() || MI.isInlineAsm() ||
        (MI.hasUnmodeledSideEffects() && Op != V6Clang::LHLD &&
         Op != V6Clang::MOVrr)) {
      DeadA = DeadH = DeadL = false;
      continue;
    }
    if ((Op == V6Clang::LXI || Op == V6Clang::LHLD || Op == V6Clang::LDA) &&
        !MI.getPreInstrSymbol() && !MI.getPostInstrSymbol() &&
        MI.getNumOperands() == 2 && MI.memoperands_empty()) {
      const MachineOperand &Addr = MI.getOperand(1);
      bool Removable = Op == V6Clang::LXI
                           ? MI.getOperand(0).getReg() == V6Clang::HL &&
                                 !Addr.getTargetFlags()
                           : Addr.isMCSymbol() &&
                                 Addr.getTargetFlags() == V6ClangII::MO_PATCH_IMM;
      if (Removable && (Op == V6Clang::LDA ? DeadA : DeadH && DeadL)) {
        MI.eraseFromParent();
        Changed = true;
        continue;
      }
    }
    auto Update = [&](Register R, bool &Dead) {
      if (MI.readsRegister(R, TRI))
        Dead = false;
      else if (MI.definesRegister(R, TRI))
        Dead = true;
    };
    Update(V6Clang::A, DeadA);
    Update(V6Clang::H, DeadH);
    Update(V6Clang::L, DeadL);
  }

  return Changed;
}

bool V6ClangLoadStoreOpt::runOnMachineFunction(MachineFunction &MF) {
  if (DisableLoadStoreOpt)
    return false;

  unsigned MaxDelta = getMaxDelta(MF);
  DenseMap<const MCSymbol *, unsigned> Refs;
  if (!MF.getFunction().getSubprogram() && !MF.hasInlineAsm())
    for (const auto &Block : MF)
      for (const auto &MI : Block)
        for (const auto &Operand : MI.operands())
          if (Operand.isMCSymbol())
            ++Refs[Operand.getMCSymbol()];

  bool Changed = false;
  for (MachineBasicBlock &MBB : MF) {
    bool Local = foldDynamicCursor(MBB);
    Local |= foldHLChain(MBB, MaxDelta);
    Local |= foldPrivateCursorSave(MBB, Refs);
    Local |= eliminateOverwrittenLoads(MBB);
    if (Local) {
      recomputeLivenessFlags(MBB);
      Changed = true;
    }
  }
  return Changed;
}

FunctionPass *llvm::createV6ClangLoadStoreOptPass() {
  return new V6ClangLoadStoreOpt();
}
