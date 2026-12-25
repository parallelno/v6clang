//===-- V6ClangRedundantFlagElim.cpp - Remove redundant ORA A / ANA A ---------===//
//
// Part of the V6CLANG backend for LLVM.
//
// Post-RA peephole: Remove ORA A (or ANA A) when the Z flag already reflects
// A's value from a preceding ALU instruction.  Both ORA A and ANA A are
// identity operations (A = A | A = A, A = A & A = A) used solely to set
// flags.  If a prior instruction already wrote A AND set FLAGS, the Z flag
// is still valid and the ORA A / ANA A is provably redundant.
//
// O91 extension: also eliminate the V6CLANG_CMP8_ZERO shape-2 expansion
// (XRA A; CMP R) when R is known to hold A's value from the last
// flag-setting ALU op and ZFlagValid is true.  The typical pattern after
// O89 (dead hi-byte elision):
//
//   <ALU op>          ; A = result; Z = (result==0) -- ZFlagValid=true
//   MOV R, A          ; R = result; FLAGS untouched
//   XRA A             ; ← start of CMP8_ZERO shape 2 -- REDUNDANT
//   CMP R             ; ← REDUNDANT
//
// Track which registers hold A's last ALU value (AValueRegs) and erase
// the triple MOV R,A + XRA A + CMP R when the conditions are met.
//
// Algorithm (per basic block, no inter-BB analysis):
//   ZFlagValid = false;  AValueRegs = {};  AValueSrc = {}
//   for each MI:
//     O17: if ZFlagValid && (ORA A || ANA A): erase
//     O91: if ZFlagValid && XRA A && next is CMP R && R in AValueRegs:
//              erase MOV R,A bridge, XRA A, CMP R
//     update ZFlagValid:
//       ALU writes A+FLAGS → true; clear+refill AValueRegs with {A}
//       MOV R,A while ZFlagValid → add R to AValueRegs
//       writes A w/o FLAGS || writes FLAGS w/o A || ctrl-flow → false; clear
//
//===----------------------------------------------------------------------===/

#include "V6Clang.h"
#include "MCTargetDesc/V6ClangMCTargetDesc.h"
#include "V6ClangInstrInfo.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallSet.h"
#include "llvm/CodeGen/LivePhysRegs.h"
#include "llvm/CodeGen/MachineBranchProbabilityInfo.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/TargetInstrInfo.h"
#include "llvm/CodeGen/TargetSubtargetInfo.h"
#include "llvm/Support/CommandLine.h"

using namespace llvm;

#define DEBUG_TYPE "v6clang-redundant-flag-elim"

static cl::opt<bool> DisableRedundantFlagElim(
    "v6clang-disable-redundant-flag-elim",
    cl::desc("Disable V6CLANG redundant ORA A / ANA A elimination"),
    cl::init(false), cl::Hidden);

namespace {

class V6ClangRedundantFlagElim : public MachineFunctionPass {
public:
  static char ID;
  V6ClangRedundantFlagElim() : MachineFunctionPass(ID) {}

  StringRef getPassName() const override {
    return "V6CLANG Redundant Flag-Setting Elimination";
  }

  bool runOnMachineFunction(MachineFunction &MF) override;

private:
  /// Return true if MI is ORA A (identity OR on accumulator).
  static bool isOraA(const MachineInstr &MI) {
    if (MI.getOpcode() != V6Clang::ORAr)
      return false;
    // ORAr operands: (outs Acc:$dst), (ins Acc:$lhs, GR8:$rs)
    // ORA A means $rs is A.
    return MI.getOperand(2).getReg() == V6Clang::A;
  }

  /// Return true if MI is ANA A (identity AND on accumulator).
  static bool isAnaA(const MachineInstr &MI) {
    if (MI.getOpcode() != V6Clang::ANAr)
      return false;
    // ANAr operands: (outs Acc:$dst), (ins Acc:$lhs, GR8:$rs)
    // ANA A means $rs is A.
    return MI.getOperand(2).getReg() == V6Clang::A;
  }

  /// Return true if MI is an ALU instruction that writes A AND sets FLAGS.
  /// After such an instruction, Z reflects A's value → ZFlagValid = true.
  static bool isAluWritesAAndFlags(const MachineInstr &MI) {
    switch (MI.getOpcode()) {
    // Register-source ALU ops (A = A op r, sets FLAGS)
    case V6Clang::ADDr:
    case V6Clang::ADCr:
    case V6Clang::SUBr:
    case V6Clang::SBBr:
    case V6Clang::ANAr:
    case V6Clang::XRAr:
    case V6Clang::ORAr:
    // Memory-source ALU ops (A = A op [HL], sets FLAGS)
    case V6Clang::ADDM:
    case V6Clang::ADCM:
    case V6Clang::SUBM:
    case V6Clang::SBBM:
    case V6Clang::ANAM:
    case V6Clang::XRAM:
    case V6Clang::ORAM:
    // Immediate ALU ops (A = A op imm, sets FLAGS)
    case V6Clang::ADI:
    case V6Clang::ACI:
    case V6Clang::SUI:
    case V6Clang::SBI:
    case V6Clang::ANI:
    case V6Clang::XRI:
    case V6Clang::ORI:
      return true;

    // INR/DCR with dst=A: writes A and sets FLAGS (except CY, but Z is set)
    case V6Clang::INRr:
    case V6Clang::DCRr:
      return MI.getOperand(0).getReg() == V6Clang::A;

    default:
      return false;
    }
  }

  /// Return true if MI writes A without setting FLAGS.
  /// After such an instruction, A's value changed but Z is stale.
  static bool isWritesANoFlags(const MachineInstr &MI) {
    switch (MI.getOpcode()) {
    // MOV A, r / MOV A, M / MVI A, imm / LDA addr / LDAX rp / POP PSW
    case V6Clang::MOVrr:
      return MI.getOperand(0).getReg() == V6Clang::A;
    case V6Clang::MOVrM:
      return MI.getOperand(0).getReg() == V6Clang::A;
    case V6Clang::MVIr:
      return MI.getOperand(0).getReg() == V6Clang::A;
    case V6Clang::LDA:
      return true; // Always writes A
    case V6Clang::LDAX:
      return true; // Always writes A
    default:
      break;
    }

    // POP PSW writes both A and FLAGS, but the Z flag after POP PSW
    // reflects the saved flags, not necessarily A's new value.
    // Conservatively invalidate.
    if (MI.getOpcode() == V6Clang::POP) {
      Register Reg = MI.getOperand(0).getReg();
      return Reg == V6Clang::PSW;
    }

    return false;
  }

  /// Return true if MI modifies FLAGS without writing A.
  /// After such an instruction, Z no longer reflects A.
  static bool isWritesFlagsNoA(const MachineInstr &MI) {
    switch (MI.getOpcode()) {
    // INR/DCR on non-A register: sets FLAGS, doesn't touch A
    case V6Clang::INRr:
    case V6Clang::DCRr:
      return MI.getOperand(0).getReg() != V6Clang::A;

    // INR M / DCR M: sets FLAGS, doesn't touch A
    case V6Clang::INRM:
    case V6Clang::DCRM:
      return true;

    // DAD: sets CY flag (and on real 8080, only CY — but we model Defs=[FLAGS])
    case V6Clang::DAD:
      return true;

    // CMP/CMPM/CPI: set FLAGS based on A-operand comparison, don't write A.
    // Z reflects comparison result, not A's own value.
    case V6Clang::CMPr:
    case V6Clang::CMPM:
    case V6Clang::CPI:
      return true;

    // Rotate instructions: modify A and set CY
    // These both write A AND set FLAGS, but only CY — Z is unchanged on 8080.
    // However, our TableGen models them as Defs=[FLAGS], so conservatively
    // treat as FLAGS-modifying.
    case V6Clang::RLC:
    case V6Clang::RRC:
    case V6Clang::RAL:
    case V6Clang::RAR:
      return true;

    // STC/CMC: only affect CY
    case V6Clang::STC:
    case V6Clang::CMC:
      return true;

    default:
      return false;
    }
  }

  /// Return true if MI is a control flow instruction (branch/call/return).
  static bool isControlFlow(const MachineInstr &MI) {
    return MI.isCall() || MI.isReturn() || MI.isBranch();
  }

  /// Return true if MI is XRA A (XOR accumulator with itself — zero A).
  static bool isXraA(const MachineInstr &MI) {
    if (MI.getOpcode() != V6Clang::XRAr)
      return false;
    // XRAr: (outs Acc:$dst), (ins Acc:$lhs, GR8:$rs)
    return MI.getOperand(2).getReg() == V6Clang::A;
  }

  /// If MI is "MOV R, A" (MOVrr with src=A, dst≠A, no patched-imm target
  /// flags), return the destination register. Otherwise return NoRegister.
  static Register getMOVrADest(const MachineInstr &MI) {
    if (MI.getOpcode() != V6Clang::MOVrr)
      return Register();
    // MOVrr: (outs GR8:$dst), (ins GR8:$src)
    const MachineOperand &Dst = MI.getOperand(0);
    const MachineOperand &Src = MI.getOperand(1);
    if (!Dst.isReg() || !Src.isReg())
      return Register();
    if (Src.getReg() != V6Clang::A || Dst.getReg() == V6Clang::A)
      return Register();
    // Skip MOVs that carry a patched-imm target flag (O61 spill-patched).
    if (Src.getTargetFlags() != 0 || Dst.getTargetFlags() != 0)
      return Register();
    return Dst.getReg();
  }

  /// Return true if register R has no reads from After (exclusive) to the
  /// end of MBB and is not live-in to any successor.  Used to confirm that
  /// the MOV R,A bridge is a dead store once CMP R is removed.
  static bool isBridgeDead(Register R,
                           MachineBasicBlock::iterator After,
                           const MachineBasicBlock &MBB) {
    MachineBasicBlock::const_iterator It = std::next(After);
    MachineBasicBlock::const_iterator E = MBB.end();
    for (; It != E; ++It) {
      if (It->readsRegister(R))
        return false;
      if (It->definesRegister(R))
        return true; // redefined before any use → safe
    }
    for (const MachineBasicBlock *Succ : MBB.successors())
      if (Succ->isLiveIn(R))
        return false;
    return true;
  }
};

} // end anonymous namespace

char V6ClangRedundantFlagElim::ID = 0;
static RegisterPass<V6ClangRedundantFlagElim> FlagPass(
  DEBUG_TYPE, "V6CLANG Redundant Flag-Setting Elimination", false, false);

static bool reuseIncomingCarry(MachineBasicBlock &Join, const TargetInstrInfo &TII,
                               const TargetRegisterInfo &TRI) {
  auto Jump = Join.getFirstTerminator();
  if (!Join.getParent()->getRegInfo().tracksLiveness() ||
      Join.pred_size() != 2 || Jump == Join.end() || std::next(Jump) != Join.end() ||
      (Jump->getOpcode() != V6Clang::JNZ && Jump->getOpcode() != V6Clang::JZ) ||
      std::distance(Join.begin(), Jump) < 2 || Join.isLiveIn(V6Clang::FLAGS))
    return false;
  auto Plain = [](const MachineInstr &MI) {
    return !MI.isBundled() && !MI.getPreInstrSymbol() && !MI.getPostInstrSymbol();
  };
  auto Move = [](const MachineInstr &MI, Register Dst, Register Src) {
    return MI.getOpcode() == V6Clang::MOVrr && MI.getOperand(0).getReg() == Dst &&
           MI.getOperand(1).getReg() == Src;
  };
  auto Read = Join.begin();
  auto Test = std::next(Read);
  if (Read->getOpcode() != V6Clang::MOVrr || Read->getOperand(0).getReg() != V6Clang::A ||
      Test->getOpcode() != V6Clang::ORAr || Test->getOperand(2).getReg() != V6Clang::A ||
      !Plain(*Read) || !Plain(*Test) || !Plain(*Jump))
    return false;
  Register Bit = Read->getOperand(1).getReg();
  if (Bit == V6Clang::A || !Join.isLiveIn(Bit) ||
      llvm::any_of(Join.liveins(), [&](const auto &Live) {
        return Live.PhysReg != Bit && TRI.regsOverlap(Bit, Live.PhysReg);
      }))
    return false;
  bool Overwritten = false;
  for (auto Pos = std::next(Test); Pos != Jump; ++Pos) {
    if (Pos->getOpcode() != V6Clang::MOVrr || !Plain(*Pos) ||
        Pos->readsRegister(V6Clang::A, &TRI) || Pos->readsRegister(Bit, &TRI))
      return false;
    Overwritten |= Pos->definesRegister(Bit, &TRI);
  }
  if (!Overwritten || llvm::any_of(Join.successors(), [&](MachineBasicBlock *Succ) {
        return llvm::any_of(Succ->liveins(), [&](const auto &Live) {
          return TRI.regsOverlap(V6Clang::PSW, Live.PhysReg);
        });
      }))
    return false;

  SmallVector<MachineInstr *, 8> Remove;
  MachineInstr *Marker = nullptr;
  MachineInstr *Shift = nullptr;
  MachineInstr *RefillCopy = nullptr;
  for (MachineBasicBlock *Pred : Join.predecessors()) {
    auto End = Pred->getFirstTerminator();
    bool Conditional = Pred->succ_size() == 2;
    if (Conditional) {
      if (Shift || End == Pred->end() ||
          (End->getOpcode() != V6Clang::JZ && End->getOpcode() != V6Clang::JNZ) ||
          std::next(End) != Pred->end())
        return false;
      for (auto *Other : Pred->successors())
        if (Other != &Join && (Other->isLiveIn(V6Clang::FLAGS) ||
            llvm::any_of(Other->liveins(), [&](const auto &Live) {
              return TRI.regsOverlap(Bit, Live.PhysReg);
            })))
          return false;
    } else if (Marker || Pred->succ_size() != 1 || End != Pred->end()) {
      return false;
    }
    if (std::distance(Pred->begin(), End) < (Conditional ? 7 : 8))
      return false;
    auto Start = std::prev(End, Conditional ? 7 : 8);
    auto Extract = Conditional ? Start : std::next(Start, 4);
    auto Add = std::next(Start, Conditional ? 5 : 1);
    auto Save = Conditional ? std::prev(End) : std::next(Start, 3);
    if (Extract->getOpcode() != V6Clang::MOVrr || Add->getOpcode() != V6Clang::ADDr ||
        Add->getOperand(2).getReg() != V6Clang::A ||
        !std::all_of(Start, End, Plain))
      return false;
    Register Input = Extract->getOperand(1).getReg();
    if (Save->getOpcode() != V6Clang::STA &&
        (Save->getOpcode() != V6Clang::MOVrr || Save->getOperand(1).getReg() != V6Clang::A ||
         Save->getOperand(0).getReg() == Bit || (!Conditional && Save->getOperand(0).getReg() == Input)))
      return false;
    auto Mask = std::next(Extract, 2);
    if (Input == Bit || Input == V6Clang::A || !Move(*Extract, V6Clang::A, Input) ||
        std::next(Extract)->getOpcode() != V6Clang::RLC || Mask->getOpcode() != V6Clang::ANI ||
        Mask->getOperand(2).getTargetFlags() || Mask->getOperand(2).getImm() != 1 ||
        !Move(*std::next(Mask), Bit, V6Clang::A))
      return false;
    if (Conditional) {
      if (!Move(*std::prev(Add), V6Clang::A, Input))
        return false;
      Shift = &*Add;
    } else {
      Marker = &*std::next(Add);
      if (!Move(*Start, Input, V6Clang::A) || Marker->getOpcode() != V6Clang::ORI ||
          Marker->getOperand(2).getTargetFlags() || Marker->getOperand(2).getImm() != 1)
        return false;
      RefillCopy = &*Start;
    }
    for (unsigned Count = 0; Count < 4; ++Count)
      Remove.push_back(&*Extract++);
  }
  if (!Marker || !Shift || !RefillCopy)
    return false;
  BuildMI(*Marker->getParent(), *Marker, Marker->getDebugLoc(), TII.get(V6Clang::INRr), V6Clang::A)
      .addReg(V6Clang::A).addReg(V6Clang::FLAGS, RegState::Implicit);
  Marker->eraseFromParent();
  for (auto *MI : Remove)
    MI->eraseFromParent();
  Read->eraseFromParent();
  Test->eraseFromParent();
  Jump->setDesc(TII.get(Jump->getOpcode() == V6Clang::JNZ ? V6Clang::JC : V6Clang::JNC));
  Join.removeLiveIn(Bit);
  Join.removeLiveIn(V6Clang::A);
  Join.addLiveIn(V6Clang::FLAGS);
  Join.sortUniqueLiveIns();
  recomputeLivenessFlags(Join);
  for (auto *Pred : Join.predecessors())
    recomputeLivenessFlags(*Pred);

  auto PlainCopy = [&](const MachineInstr &Copy) {
    return Plain(Copy) && !Copy.getFlags() && Copy.getNumOperands() == 2 &&
           !Copy.getOperand(1).isUndef();
  };
  if (PlainCopy(*RefillCopy) && RefillCopy->getOperand(0).isDead()) {
    auto *Refill = RefillCopy->getParent();
    RefillCopy->eraseFromParent();
    recomputeLivenessFlags(*Refill);
  }

  auto *Fast = Shift->getParent();
  auto Copy = std::prev(Shift->getIterator());
  if (Copy != Fast->instr_begin() && PlainCopy(*Copy) && Copy->getOperand(1).isKill()) {
    auto Load = std::prev(Copy);
    if (Load->getOpcode() == V6Clang::MVIr && !Load->isBundled() &&
        !Load->getFlags() && !Load->getPostInstrSymbol() && Load->getNumOperands() == 2 &&
        Load->getOperand(0).getReg() == Copy->getOperand(1).getReg() &&
        Load->getOperand(1).isImm() &&
        (!Load->getPreInstrSymbol() ||
         Load->getOperand(1).getTargetFlags() == V6ClangII::MO_PATCH_IMM)) {
      Load->getOperand(0).setReg(V6Clang::A);
      Copy->eraseFromParent();
      recomputeLivenessFlags(*Fast);
    }
  }
  return true;
}

static bool reuseRotateCarry(MachineBasicBlock &Block, const TargetInstrInfo &TII,
                             const TargetRegisterInfo &TRI) {
  auto Jump = Block.getFirstTerminator();
  if (!Block.getParent()->getRegInfo().tracksLiveness() || Jump == Block.end() ||
      std::next(Jump) != Block.end() ||
      (Jump->getOpcode() != V6Clang::JZ && Jump->getOpcode() != V6Clang::JNZ) ||
      std::distance(Block.begin(), Jump) < 6)
    return false;
  auto Mask = std::prev(Jump);
  auto Restore = std::prev(Mask);
  auto Write = std::prev(Restore);
  auto Rotate = std::prev(Write);
  auto Read = std::prev(Rotate);
  auto Plain = [](const MachineInstr &Inst) {
    return !Inst.isBundled() && !Inst.getFlags() && !Inst.getPreInstrSymbol() &&
           !Inst.getPostInstrSymbol();
  };
  auto Move = [&](const MachineInstr &Inst) {
    return Inst.getOpcode() == V6Clang::MOVrr && Inst.getNumOperands() == 2 &&
           !Inst.getOperand(1).isUndef() && Plain(Inst);
  };
  if (!Plain(*Jump) || Jump->getNumOperands() != 2 || !Plain(*Mask) ||
      Mask->getOpcode() != V6Clang::ANI || Mask->getNumOperands() != 4 ||
      !Mask->getOperand(2).isImm() || Mask->getOperand(2).getTargetFlags() ||
      Mask->getOperand(2).getImm() != 1 || !Move(*Restore) ||
      Restore->getOperand(0).getReg() != V6Clang::A || !Move(*Write) ||
      Write->getOperand(1).getReg() != V6Clang::A || !Plain(*Rotate) ||
      Rotate->getOpcode() != V6Clang::RAR || Rotate->getNumOperands() != 4 ||
      Rotate->getOperand(1).isUndef() || !Move(*Read) ||
      Read->getOperand(0).getReg() != V6Clang::A)
    return false;
  Register Byte = Read->getOperand(1).getReg();
  Register Saved = Restore->getOperand(1).getReg();
  if (Byte == Saved || Saved == V6Clang::A || Byte == V6Clang::A ||
      Write->getOperand(0).getReg() != Byte)
    return false;
  for (auto *Succ : Block.successors())
    for (const auto &Live : Succ->liveins())
      if (TRI.regsOverlap(Live.PhysReg, Saved) ||
          TRI.regsOverlap(Live.PhysReg, V6Clang::A) ||
          TRI.regsOverlap(Live.PhysReg, V6Clang::FLAGS))
        return false;

  auto Save = Read;
  while (Save != Block.begin()) {
    --Save;
    if (Move(*Save) && Save->getOperand(0).getReg() == Saved &&
        Save->getOperand(1).getReg() == Byte) {
      Jump->setDesc(TII.get(Jump->getOpcode() == V6Clang::JZ ? V6Clang::JNC
                                                             : V6Clang::JC));
      Save->eraseFromParent();
      Restore->eraseFromParent();
      Mask->eraseFromParent();
      recomputeLivenessFlags(Block);
      return true;
    }
    if (!Plain(*Save) || Save->isCall() || Save->isInlineAsm() ||
        Save->readsRegister(Saved, &TRI) || Save->modifiesRegister(Saved, &TRI) ||
        Save->modifiesRegister(Byte, &TRI))
      break;
  }
  return false;
}

static bool foldConditionalAdd(MachineBasicBlock &Head, const TargetInstrInfo &TII,
                               const TargetRegisterInfo &TRI) {
  auto Jump = Head.getFirstTerminator();
  if (!Head.getParent()->getRegInfo().tracksLiveness() ||
      Jump == Head.end() || std::next(Jump) != Head.end() ||
      (Jump->getOpcode() != V6Clang::JC && Jump->getOpcode() != V6Clang::JNC) ||
      std::distance(Head.begin(), Jump) < 2 || Head.succ_size() != 2 ||
      !Jump->getOperand(0).isMBB())
    return false;
  auto *Arm = Head.getNextNode();
  auto *Join = Jump->getOperand(0).getMBB();
  if (!Arm || Arm->getNextNode() != Join || !Head.isSuccessor(Arm) ||
      !Head.isSuccessor(Join) || Arm->pred_size() != 1 || Arm->succ_size() != 1 ||
      !Arm->isSuccessor(Join) || Join->pred_size() != 2 || Arm->hasAddressTaken() ||
      Join->hasAddressTaken() || Arm->isEHPad() || Join->isEHPad() ||
      Arm->size() != 1 || Join->empty())
    return false;
  auto Low = std::prev(Jump);
  auto High = std::prev(Low);
  auto &Zero = Arm->front();
  auto &Add = Join->front();
  for (const MachineInstr *MI : {&*High, &*Low, &*Jump, &Zero, &Add})
    if (MI->isBundled() || MI->getPreInstrSymbol() || MI->getPostInstrSymbol())
      return false;
  if (Zero.getOpcode() != V6Clang::LXI || !Zero.getOperand(1).isImm() ||
      Zero.getOperand(1).getTargetFlags() || Zero.getOperand(1).getImm() ||
      Add.getOpcode() != V6Clang::DAD || High->getOpcode() != V6Clang::MOVrr ||
      Low->getOpcode() != V6Clang::MOVrr)
    return false;
  Register Temp = Zero.getOperand(0).getReg();
  if ((Temp != V6Clang::DE && Temp != V6Clang::BC) ||
      Add.getOperand(0).getReg() != Temp)
    return false;
  Register Src = Temp == V6Clang::DE ? V6Clang::BC : V6Clang::DE;
  auto Copies = [&](const MachineInstr &Move, unsigned Half) {
    return Move.getOperand(0).getReg() == TRI.getSubReg(Temp, Half) &&
           Move.getOperand(1).getReg() == TRI.getSubReg(Src, Half) &&
           !Move.getOperand(1).isUndef();
  };
  if (!Copies(*High, V6Clang::sub_hi) || !Copies(*Low, V6Clang::sub_lo))
    return false;
  for (auto It = std::next(Join->begin()); It != Join->end(); ++It) {
    if (It->isInlineAsm() || It->isCall() || It->isBundled() ||
        It->readsRegister(V6Clang::FLAGS, &TRI))
      return false;
    if (!It->modifiesRegister(V6Clang::FLAGS, &TRI))
      continue;
    if (It->getOpcode() == V6Clang::INRr || It->getOpcode() == V6Clang::DCRr ||
        It->getOpcode() == V6Clang::INRM || It->getOpcode() == V6Clang::DCRM)
      return false;
    break;
  }
  LivePhysRegs Live(TRI);
  Live.addLiveOuts(*Join);
  for (auto It = Join->end(); It != std::next(Join->begin());)
    Live.stepBackward(*--It);
  const auto &MRI = Head.getParent()->getRegInfo();
  if (!Live.available(MRI, Temp))
    return false;
  for (MCRegAliasIterator Alias(V6Clang::FLAGS, &TRI, true); Alias.isValid(); ++Alias)
    if (Live.contains(*Alias))
      return false;

  if (Head.hasSuccessorProbabilities()) {
    MachineBranchProbabilityInfo Probabilities;
    auto First = Head.succ_begin();
    auto Second = std::next(First);
    auto FirstProb = Probabilities.getEdgeProbability(&Head, First);
    Head.setSuccProbability(First, Probabilities.getEdgeProbability(&Head, Second));
    Head.setSuccProbability(Second, FirstProb);
  }
  Jump->setDesc(TII.get(Jump->getOpcode() == V6Clang::JC ? V6Clang::JNC
                                                        : V6Clang::JC));
  High->eraseFromParent();
  Low->eraseFromParent();
  Zero.eraseFromParent();
  Add.getOperand(0).setReg(Src);
  Arm->splice(Arm->end(), Join, Add.getIterator());
  recomputeLiveIns(*Join);
  recomputeLiveIns(*Arm);
  recomputeLivenessFlags(*Join);
  recomputeLivenessFlags(*Arm);
  recomputeLivenessFlags(Head);
  return true;
}

bool V6ClangRedundantFlagElim::runOnMachineFunction(MachineFunction &MF) {
  if (DisableRedundantFlagElim)
    return false;

  bool Changed = false;

  for (MachineBasicBlock &MBB : MF) {
    // ADD A puts the original sign bit into carry. Reuse it instead of
    // restoring the sign flags with INR/DCR on a saved copy.
    const auto *TII = MF.getSubtarget().getInstrInfo();
    const auto *TRI = MF.getSubtarget().getRegisterInfo();
    Changed |= reuseIncomingCarry(MBB, *TII, *TRI);
    Changed |= reuseRotateCarry(MBB, *TII, *TRI);
    Changed |= foldConditionalAdd(MBB, *TII, *TRI);
    auto Jump = MBB.getFirstTerminator();
    if (Jump != MBB.end() &&
        (Jump->getOpcode() == V6Clang::JP || Jump->getOpcode() == V6Clang::JM) &&
        std::distance(MBB.begin(), Jump) >= 4 &&
        isBridgeDead(V6Clang::FLAGS, Jump, MBB)) {
      auto Dec = std::prev(Jump);
      auto Inc = std::prev(Dec);
      auto Add = std::prev(Inc);
      auto Copy = std::prev(Add);
      Register Saved = getMOVrADest(*Copy);
      if (Saved && Add->getOpcode() == V6Clang::ADDr &&
          Add->getOperand(2).getReg() == V6Clang::A &&
          Inc->getOpcode() == V6Clang::INRr && Inc->getOperand(0).getReg() == Saved &&
          Dec->getOpcode() == V6Clang::DCRr && Dec->getOperand(0).getReg() == Saved &&
          !Copy->getPreInstrSymbol() && !Inc->getPreInstrSymbol() &&
          !Dec->getPreInstrSymbol()) {
        Jump->setDesc(TII->get(Jump->getOpcode() == V6Clang::JP
                                  ? V6Clang::JNC : V6Clang::JC));
        Add->clearRegisterDeads(V6Clang::FLAGS);
        Dec->eraseFromParent();
        Inc->eraseFromParent();
        if (llvm::none_of(MBB.successors(), [&](MachineBasicBlock *Succ) {
              return llvm::any_of(Succ->liveins(), [&](const auto &LI) {
                return TRI->regsOverlap(Saved, LI.PhysReg);
              });
            }) && isBridgeDead(Saved, Jump, MBB))
          Copy->eraseFromParent();
        Changed = true;
      }
    }
    bool ZFlagValid = false;
    // O91: registers known to hold A's value from the last ALU op.
    SmallSet<Register, 4> AValueRegs;
    // O91: maps each register in AValueRegs to the MOV R,A that wrote it.
    DenseMap<Register, MachineInstr *> AValueSrc;

    // Manual iterator loop so we can erase look-ahead instructions (O91)
    // without invalidating the current position.
    MachineBasicBlock::iterator CurMI = MBB.begin();
    while (CurMI != MBB.end()) {
      MachineInstr &MI = *CurMI;
      MachineBasicBlock::iterator NextMI = std::next(CurMI);

      // --- O17: redundant ORA A / ANA A ---
      if (ZFlagValid && (isOraA(MI) || isAnaA(MI))) {
        MI.eraseFromParent();
        Changed = true;
        CurMI = NextMI;
        continue;
      }

      // --- O91: XRA A + CMP R where R holds A's last ALU value ---
      // Pattern: after an ALU op sets Z, code does MOV R,A then
      // V6CLANG_CMP8_ZERO shape 2 (XRA A; CMP R).  Z is already valid,
      // so the entire triple is redundant.
      if (ZFlagValid && isXraA(MI) && NextMI != MBB.end() &&
          NextMI->getOpcode() == V6Clang::CMPr) {
        // CMPr: (outs), (ins Acc:$lhs, GR8:$rs)
        Register CmpSrc = NextMI->getOperand(1).getReg();
        if (AValueRegs.count(CmpSrc)) {
          // Confirm the bridge MOV R,A is safe to erase: R must be dead
          // after CMP R (i.e. R is not used beyond this comparison).
          MachineInstr *BridgeMI = AValueSrc.lookup(CmpSrc);
          if (!BridgeMI || isBridgeDead(CmpSrc, NextMI, MBB)) {
            // Check no pre-instr symbol on XRA A or CMP R (O61 safety).
            if (!MI.getPreInstrSymbol() && !NextMI->getPreInstrSymbol()) {
              // Save iterator past CMP R before erasing anything.
              MachineBasicBlock::iterator AfterCmp = std::next(NextMI);
              if (BridgeMI)
                BridgeMI->eraseFromParent(); // MOV R,A — dead store
              NextMI->eraseFromParent();     // CMP R
              MI.eraseFromParent();          // XRA A
              Changed = true;
              // ZFlagValid and AValueRegs remain — Z is still valid.
              CurMI = AfterCmp;
              continue;
            }
          }
        }
      }

      // --- State update ---
      if (isAluWritesAAndFlags(MI)) {
        ZFlagValid = true;
        AValueRegs.clear();
        AValueSrc.clear();
        AValueRegs.insert(V6Clang::A); // A itself holds the fresh result
      } else if (ZFlagValid) {
        // Track MOV R, A copies that propagate the ALU result value.
        Register MovDst = getMOVrADest(MI);
        if (MovDst.isValid()) {
          AValueRegs.insert(MovDst);
          AValueSrc[MovDst] = &MI;
          CurMI = NextMI;
          continue; // do not fall into the reset path below
        }
        // Any other write to a tracked register invalidates it.
        for (const MachineOperand &MO : MI.operands()) {
          if (MO.isReg() && MO.isDef() && MO.getReg().isValid()) {
            AValueRegs.erase(MO.getReg());
            AValueSrc.erase(MO.getReg());
          }
        }
        // Writes to A or FLAGS reset everything.
        if (isWritesANoFlags(MI) || isWritesFlagsNoA(MI) || isControlFlow(MI)) {
          ZFlagValid = false;
          AValueRegs.clear();
          AValueSrc.clear();
        }
      } else if (isWritesANoFlags(MI) || isWritesFlagsNoA(MI) ||
                 isControlFlow(MI)) {
        ZFlagValid = false;
        AValueRegs.clear();
        AValueSrc.clear();
      }
      // else: instruction doesn't touch A or FLAGS → ZFlagValid unchanged

      CurMI = NextMI;
    }
  }

  return Changed;
}

FunctionPass *llvm::createV6ClangRedundantFlagElimPass() {
  return new V6ClangRedundantFlagElim();
}
