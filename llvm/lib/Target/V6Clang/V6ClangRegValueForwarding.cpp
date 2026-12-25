//===-- V6ClangRegValueForwarding.cpp - Cross-BB physreg value forwarding -----===//
//
// Part of the V6CLANG backend for LLVM.
//
// O92: Unified cross-BB physical-register value-forwarding pass.
//
// A single forward dataflow analysis over the post-RA MIR CFG that tracks,
// for each physical register, whether it provably holds the contents of
// another register (Reg) or a known immediate (Const).  When an instruction
// re-establishes a value the destination register already holds, the write is
// redundant and is erased.  This subsumes three older, partial, block-local
// implementations of the same idea:
//
//   * V6ClangAccumulatorPlanning::eliminateRedundantAccMoves (A-specific, local)
//   * V6ClangPeephole::eliminateRedundantMov                 (adjacent only)
//
// Unlike those, this pass reasons across basic-block edges, including loop
// back-edges, via an iterative fixpoint.  That is what lets it delete a
// `MOV A, D` reload that is loop-invariant and redundant on every iteration
// (the fannkuch / acc-park pattern) — something the local passes and upstream
// machine-cp cannot prove.
//
// Lattice (per physreg):
//
//        Top  (unknown / not in map)
//       /        \
//   Reg(R)        Const(C)
//       \        /
//        Bottom  (conflict — represented as absence after meet)
//
// Soundness notes:
//   * All "defines reg" checks and invalidations are alias-correct via
//     TargetRegisterInfo::regsOverlap, so defining D invalidates DE, writing
//     A invalidates PSW, LXI H invalidates H/L/HL, etc.
//   * O61 patched immediates (a `MVI r, 0` whose imm byte is self-modified at
//     runtime, marked by a pre-instr symbol or MO_PATCH_IMM target flag) are
//     never recorded as Const and never erased.
//   * Neither redundant moves nor private patch accesses define FLAGS.
//   * `ORA A` / `ANA A` write A but preserve its value (A|A == A, A&A == A);
//     they are treated as non-clobbering so the common `MOV D, A; ORA A`
//     zero-test prologue does not destroy the A == D equality.
//
//===----------------------------------------------------------------------===//

#include "V6Clang.h"
#include "V6ClangInstrInfo.h"
#include "MCTargetDesc/V6ClangMCTargetDesc.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/PostOrderIterator.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/CodeGen/LivePhysRegs.h"
#include "llvm/CodeGen/MachineBasicBlock.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/MachineInstr.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineLoopInfo.h"
#include "llvm/CodeGen/MachineOperand.h"
#include "llvm/CodeGen/TargetRegisterInfo.h"
#include "llvm/CodeGen/TargetSubtargetInfo.h"
#include "llvm/MC/MCRegisterInfo.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Debug.h"

using namespace llvm;

#define DEBUG_TYPE "v6clang-reg-value-forwarding"

static cl::opt<bool> DisableRegValueForwarding(
    "v6clang-disable-reg-value-forwarding",
    cl::desc("Disable V6CLANG cross-BB physical-register value forwarding (O92)"),
    cl::init(false), cl::Hidden);

namespace {

/// Per-register lattice value.  Top is represented by absence from the map.
struct ValState {
  enum Kind { Reg, Const } K;
  Register R;     // valid when K == Reg: this register equals R's contents
  int64_t C;      // valid when K == Const: this register holds immediate C

  static ValState reg(Register R) { return {Reg, R, 0}; }
  static ValState constant(int64_t C) { return {Const, Register(), C}; }

  bool operator==(const ValState &O) const {
    if (K != O.K)
      return false;
    return K == Reg ? R == O.R : C == O.C;
  }
  bool operator!=(const ValState &O) const { return !(*this == O); }
};

/// Map physreg -> known value.  Absence means Top (unknown).
using StateMap = DenseMap<Register, ValState>;

class V6ClangRegValueForwarding : public MachineFunctionPass {
public:
  static char ID;
  V6ClangRegValueForwarding() : MachineFunctionPass(ID) {}

  StringRef getPassName() const override {
    return "V6CLANG Register Value Forwarding";
  }

  bool runOnMachineFunction(MachineFunction &MF) override;

  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.addRequired<MachineLoopInfo>();
    AU.setPreservesCFG();
    MachineFunctionPass::getAnalysisUsage(AU);
  }

private:
  const TargetRegisterInfo *TRI = nullptr;

  /// Return the value `R` is known to hold; defaults to Reg(R) (itself).
  ValState getCanon(const StateMap &S, Register R) const {
    auto It = S.find(R);
    if (It != S.end())
      return It->second;
    return ValState::reg(R);
  }

  /// Invalidate `Reg` and everything that aliased or referenced it.
  void clobberReg(StateMap &S, Register Reg) const;

  /// Invalidate every tracked register clobbered by a call's reg-mask.
  void clobberMask(StateMap &S, const uint32_t *Mask) const;

  /// True iff this is an `ORA A` / `ANA A` that preserves A's value.
  static bool isValuePreservingAccOp(const MachineInstr &MI);

  /// Run the transfer function over MBB starting from `In`; returns the
  /// out-state. When transforming, record the destinations of erased loads.
  using RemovedDefs = SmallVector<std::pair<MachineBasicBlock *, Register>, 16>;
  StateMap transfer(MachineBasicBlock &MBB, const StateMap &In,
                    RemovedDefs *Removed = nullptr);

  /// Meet (intersection) of two states into `A`.  Returns true if A changed.
  static bool meetInto(StateMap &A, const StateMap &B);
};

} // end anonymous namespace

char V6ClangRegValueForwarding::ID = 0;

/// True if MI is an O61 patched-immediate site: it carries a pre-instr
/// `.LLo61_N:` label (referenced by SHLD/STA spills) and/or its imm operand is
/// flagged MO_PATCH_IMM.  The byte is rewritten at runtime, so its value is
/// not statically known and the instruction must never be erased.
/// (Mirror of the canonical helper in V6ClangPeephole.cpp.)
static bool isO61PatchedImm(const MachineInstr &MI) {
  if (MI.getPreInstrSymbol())
    return true;
  for (const MachineOperand &MO : MI.operands())
    if (MO.getTargetFlags() != 0)
      return true;
  return false;
}

bool V6ClangRegValueForwarding::isValuePreservingAccOp(const MachineInstr &MI) {
  unsigned Op = MI.getOpcode();
  if (Op != V6Clang::ORAr && Op != V6Clang::ANAr)
    return false;
  // Operands: (dst=A, lhs=A, rs).  `ORA A` / `ANA A` iff rs == A.
  return MI.getNumOperands() >= 3 && MI.getOperand(2).isReg() &&
         MI.getOperand(2).getReg() == V6Clang::A;
}

void V6ClangRegValueForwarding::clobberReg(StateMap &S, Register Reg) const {
  SmallVector<Register, 4> ToErase;
  for (const auto &KV : S) {
    if (TRI->regsOverlap(KV.first, Reg) ||
        (KV.second.K == ValState::Reg &&
         TRI->regsOverlap(KV.second.R, Reg)))
      ToErase.push_back(KV.first);
  }
  for (Register R : ToErase)
    S.erase(R);
}

void V6ClangRegValueForwarding::clobberMask(StateMap &S,
                                        const uint32_t *Mask) const {
  SmallVector<Register, 8> ToErase;
  for (const auto &KV : S) {
    bool KeyClobbered = MachineOperand::clobbersPhysReg(Mask, KV.first.asMCReg());
    bool RefClobbered =
        KV.second.K == ValState::Reg &&
        MachineOperand::clobbersPhysReg(Mask, KV.second.R.asMCReg());
    if (KeyClobbered || RefClobbered)
      ToErase.push_back(KV.first);
  }
  for (Register R : ToErase)
    S.erase(R);
}

static bool forwardPatchedByte(MachineInstr &Load, const MCSymbol *Slot,
                               const TargetInstrInfo &TII,
                               const TargetRegisterInfo &TRI) {
  auto &Block = *Load.getParent();
  if (Load.getFlags() || Load.getOperand(0).getReg() != V6Clang::A)
    return false;
  auto Pos = Load.getIterator();
  while (Pos != Block.instr_begin()) {
    auto &MI = *--Pos;
    if (MI.isBundled() || MI.getFlags() || MI.getPostInstrSymbol() ||
        !MI.memoperands_empty() || MI.readsRegister(V6Clang::A, &TRI) ||
        MI.modifiesRegister(V6Clang::A, &TRI))
      return false;
    switch (MI.getOpcode()) {
    case V6Clang::MVIr:
      if (MI.getPreInstrSymbol() == Slot) {
        if (MI.getNumOperands() != 2 || !MI.getOperand(1).isImm() ||
            MI.getOperand(1).getTargetFlags() != V6ClangII::MO_PATCH_IMM)
          return false;
        BuildMI(Block, std::next(Pos), Load.getDebugLoc(),
                TII.get(V6Clang::MOVrr), V6Clang::A)
            .addReg(MI.getOperand(0).getReg());
        return true;
      }
      break;
    case V6Clang::SHLD:
      if (!MI.getOperand(1).isMCSymbol() ||
          MI.getOperand(1).getTargetFlags() != V6ClangII::MO_PATCH_IMM ||
          MI.getOperand(1).getMCSymbol() == Slot)
        return false;
      break;
    case V6Clang::LXI:
    case V6Clang::DAD:
    case V6Clang::XCHG:
      break;
    default:
      return false;
    }
  }
  return false;
}

static bool hoistSharedPatchReload(MachineBasicBlock &Block) {
  if (Block.succ_size() != 2)
    return false;
  auto Jump = Block.getFirstTerminator();
  if (Jump == Block.end() || std::next(Jump) != Block.end() ||
      !Jump->isConditionalBranch() || Jump->isBundled() || Jump->getFlags() ||
      Jump->getPreInstrSymbol() || Jump->getPostInstrSymbol() ||
      Jump->getNumOperands() != 2 || !Jump->getOperand(0).isMBB() ||
      !Jump->getOperand(1).isReg() || Jump->getOperand(1).getReg() != V6Clang::FLAGS)
    return false;

  MachineInstr *Site = nullptr, *Reload = nullptr;
  for (auto *Arm : Block.successors()) {
    if (Arm == &Block || Arm->pred_size() != 1 || Arm->hasAddressTaken() ||
        Arm->isEHPad() || Arm->empty())
      return false;
    auto &Load = Arm->front();
    if (Load.isBundled() || Load.getFlags() || Load.getPostInstrSymbol() ||
        !Load.memoperands_empty() || Load.getNumOperands() != 2 ||
        Load.getOperand(1).getTargetFlags() != V6ClangII::MO_PATCH_IMM)
      return false;
    if (Load.getOpcode() == V6Clang::LXI && Load.getPreInstrSymbol() &&
        Load.getOperand(1).isImm())
      Site = &Load;
    else if (Load.getOpcode() == V6Clang::LHLD && !Load.getPreInstrSymbol() &&
             Load.getOperand(1).isMCSymbol())
      Reload = &Load;
    else
      return false;
    if (Load.getOperand(0).getReg() != V6Clang::HL)
      return false;
  }
  if (!Site || !Reload || Site->getPreInstrSymbol() != Reload->getOperand(1).getMCSymbol())
    return false;

  Block.splice(Jump, Site->getParent(), Site->getIterator());
  Reload->eraseFromParent();
  for (auto *Arm : Block.successors()) {
    Arm->addLiveIn(V6Clang::HL);
    Arm->sortUniqueLiveIns();
    recomputeLivenessFlags(*Arm);
  }
  recomputeLivenessFlags(Block);
  return true;
}

static bool combinePatchedByteLoads(MachineBasicBlock &Block,
                                    const TargetRegisterInfo &TRI) {
  using namespace V6Clang;
  const auto &TII = *Block.getParent()->getSubtarget().getInstrInfo();
  bool Changed = false;
  for (MachineInstr &Load : Block) {
    if (Load.getOpcode() != MVIr || Load.isBundled() || Load.getFlags() ||
        !Load.getPreInstrSymbol() || Load.getPostInstrSymbol() ||
        Load.getNumOperands() != 2 || !Load.memoperands_empty() ||
        !Load.getOperand(1).isImm() || Load.getOperand(1).getImm() != 0 ||
        Load.getOperand(1).getTargetFlags() != V6ClangII::MO_PATCH_IMM)
      continue;
    Register Low = Load.getOperand(0).getReg();
    Register Pair = Low == E ? DE : Low == C ? BC : Low == L ? HL : NoRegister;
    if (!Pair)
      continue;
    Register High = TRI.getSubReg(Pair, sub_hi);
    for (auto Pos = std::next(Load.getIterator()); Pos != Block.instr_end(); ++Pos) {
      if (Pos->isBundled() || Pos->getFlags() || Pos->getPreInstrSymbol() ||
          Pos->getPostInstrSymbol() || Pos->readsRegister(High, &TRI))
        break;
      unsigned Op = Pos->getOpcode();
      if (Op == MVIr && Pos->getNumOperands() == 2 && Pos->memoperands_empty() &&
          Pos->getOperand(0).getReg() == High && Pos->getOperand(1).isImm() &&
          !Pos->getOperand(1).getTargetFlags() && Pos->getOperand(1).getImm() == 0) {
        Load.setDesc(TII.get(LXI));
        Load.getOperand(0).setReg(Pair);
        Pos->eraseFromParent();
        Changed = true;
        break;
      }
      if ((Op != MOVrr && Op != SHLD && Op != LXI) ||
          Pos->modifiesRegister(High, &TRI) || Pos->modifiesRegister(Low, &TRI))
        break;
    }
  }
  if (Changed)
    recomputeLivenessFlags(Block);
  return Changed;
}

// Patch storage is private to this function. Keep facts local, invalidate
// on indirect stores and never remove the labelled immediate itself.
static bool forwardPatchSlots(MachineBasicBlock &MBB,
                              const TargetRegisterInfo &TRI) {
  const auto &TII = *MBB.getParent()->getSubtarget().getInstrInfo();
  const MCSymbol *Acc = nullptr, *HL = nullptr, *DE = nullptr;
  bool Changed = false;
  for (MachineInstr &MI : llvm::make_early_inc_range(MBB)) {
    if (MI.isDebugInstr())
      continue;
    unsigned Op = MI.getOpcode();
    if (MI.isCall() || MI.isInlineAsm() || MI.isBundled() || MI.isTerminator()) {
      Acc = HL = DE = nullptr;
      continue;
    }
    if ((Op == V6Clang::LDA || Op == V6Clang::STA ||
         Op == V6Clang::LHLD || Op == V6Clang::SHLD) &&
        MI.getNumOperands() == 2 && !MI.getOperand(0).isUndef() &&
        MI.getOperand(1).isMCSymbol() &&
        MI.getOperand(1).getTargetFlags() == V6ClangII::MO_PATCH_IMM &&
        !MI.getPreInstrSymbol() && !MI.getPostInstrSymbol() &&
        MI.memoperands_empty()) {
      const MCSymbol *Slot = MI.getOperand(1).getMCSymbol();
      auto &Current = (Op == V6Clang::LDA || Op == V6Clang::STA) ? Acc : HL;
      if (Slot == Current || (Op == V6Clang::LHLD && Slot == DE)) {
        if (Slot != Current) {
          // Two MOVs cost less than LHLD and preserve the source pair.
          BuildMI(MBB, MI, MI.getDebugLoc(), TII.get(V6Clang::MOVrr), V6Clang::L)
              .addReg(V6Clang::E);
          BuildMI(MBB, MI, MI.getDebugLoc(), TII.get(V6Clang::MOVrr), V6Clang::H)
              .addReg(V6Clang::D);
        }
        MI.eraseFromParent();
        Changed = true;
      } else if (Op == V6Clang::LDA && forwardPatchedByte(MI, Slot, TII, TRI)) {
        MI.eraseFromParent();
        Changed = true;
      } else if (MI.mayStore()) {
        if (DE == Slot)
          DE = nullptr;
        if (HL == Slot)
          HL = nullptr;
        if (Acc == Slot)
          Acc = nullptr;
      }
      Current = Slot;
      continue;
    }
    if (Op == V6Clang::XCHG && MI.getNumOperands() == 4) {
      for (const MachineOperand &MO : MI.operands())
        if (MO.isReg() && MO.isUse() && MO.isUndef())
          (MO.getReg() == V6Clang::HL ? HL : DE) = nullptr;
      std::swap(HL, DE);
      continue;
    }
    if (MI.mayStore() ||
        (MI.hasUnmodeledSideEffects() && Op != V6Clang::MOVrr)) {
      Acc = HL = DE = nullptr;
      continue;
    }
    const MCSymbol *Site = nullptr;
    if ((Op == V6Clang::MVIr || Op == V6Clang::LXI) &&
        MI.getOperand(1).isImm() &&
        MI.getOperand(1).getTargetFlags() == V6ClangII::MO_PATCH_IMM)
      Site = MI.getPreInstrSymbol();
    if (MI.modifiesRegister(V6Clang::A, &TRI))
      Acc = Op == V6Clang::MVIr ? Site : nullptr;
    if (MI.modifiesRegister(V6Clang::HL, &TRI))
      HL = Op == V6Clang::LXI ? Site : nullptr;
    if (MI.modifiesRegister(V6Clang::DE, &TRI))
      DE = Op == V6Clang::LXI ? Site : nullptr;
  }
  return Changed;
}

StateMap V6ClangRegValueForwarding::transfer(MachineBasicBlock &MBB,
                                            const StateMap &In,
                                            RemovedDefs *Removed) {
  StateMap S = In;
  for (MachineInstr &MI : llvm::make_early_inc_range(MBB)) {
    if (MI.isDebugInstr())
      continue;

    unsigned Op = MI.getOpcode();

    // --- Redundant register-to-register move ---------------------------
    if (Op == V6Clang::MOVrr) {
      Register Rd = MI.getOperand(0).getReg();
      Register Rs = MI.getOperand(1).getReg();
      ValState Cs = getCanon(S, Rs);
      ValState Cd = getCanon(S, Rd);
      if (Cd == Cs) {
        // Rd already holds Rs's value — the move is a no-op.
        if (Removed) {
          LLVM_DEBUG(dbgs() << "  erase redundant " << MI);
          Removed->emplace_back(&MBB, Rd);
          MI.eraseFromParent();
        }
        continue; // state unchanged
      }
      clobberReg(S, Rd);
      S[Rd] = Cs;
      continue;
    }

    // --- Redundant immediate load --------------------------------------
    if (Op == V6Clang::MVIr) {
      Register Rd = MI.getOperand(0).getReg();
      if (isO61PatchedImm(MI) || !MI.getOperand(1).isImm()) {
        // Runtime-patched or symbolic: value not statically known.
        clobberReg(S, Rd);
        continue;
      }
      int64_t Imm = MI.getOperand(1).getImm();
      ValState Cd = getCanon(S, Rd);
      if (Cd.K == ValState::Const && Cd.C == Imm) {
        if (Removed) {
          LLVM_DEBUG(dbgs() << "  erase redundant " << MI);
          Removed->emplace_back(&MBB, Rd);
          MI.eraseFromParent();
        }
        continue; // state unchanged
      }
      clobberReg(S, Rd);
      S[Rd] = ValState::constant(Imm);
      continue;
    }

    // --- Value-preserving accumulator ops (ORA A / ANA A) --------------
    // These write A and FLAGS but leave A's value unchanged; do not clobber.
    if (isValuePreservingAccOp(MI))
      continue;

    // --- Inline asm: unknown effects, drop everything ------------------
    if (MI.isInlineAsm()) {
      S.clear();
      continue;
    }

    // --- Generic instruction: invalidate all defs and reg-masks --------
    for (const MachineOperand &MO : MI.operands()) {
      if (MO.isRegMask())
        clobberMask(S, MO.getRegMask());
    }
    for (const MachineOperand &MO : MI.operands()) {
      if (MO.isReg() && MO.isDef() && MO.getReg())
        clobberReg(S, MO.getReg());
    }
    for (const MachineOperand &MO : MI.implicit_operands()) {
      if (MO.isReg() && MO.isDef() && MO.getReg())
        clobberReg(S, MO.getReg());
    }
  }

  return S;
}

bool V6ClangRegValueForwarding::meetInto(StateMap &A, const StateMap &B) {
  // Intersection: keep only entries present in both with equal value.
  SmallVector<Register, 8> ToErase;
  for (const auto &KV : A) {
    auto It = B.find(KV.first);
    if (It == B.end() || It->second != KV.second)
      ToErase.push_back(KV.first);
  }
  for (Register R : ToErase)
    A.erase(R);
  return !ToErase.empty();
}

static bool canHoistConstant(const MachineInstr &Load, const MachineLoop &Loop,
                             const TargetRegisterInfo &TRI) {
  Register R = Load.getOperand(0).getReg();
  if (R == V6Clang::SP)
    return false;
  for (const MachineBasicBlock *BB : Loop.blocks()) {
    // A read before the load needs the incoming value on the first trip.
    bool Before = BB == Loop.getHeader();
    for (const MachineInstr &I : *BB) {
      if (&I == &Load) {
        Before = false;
        continue;
      }
      if (I.isDebugInstr())
        continue;
      if (I.isCall() || I.isInlineAsm() || I.isBundled() ||
          I.modifiesRegister(R, &TRI) || (Before && I.readsRegister(R, &TRI)))
        return false;
    }
  }
  return true;
}

// Allocation can rematerialize a constant in the loop to shorten its live
// range. After pair expansion the destination may actually be invariant.
static bool hoistLoopConstants(MachineLoop &Loop, const TargetRegisterInfo &TRI) {
  auto *Pre = Loop.getLoopPreheader();
  auto *Header = Loop.getHeader();
  if (!Pre || Header->hasAddressTaken() || Header->isEHPad())
    return false;
  auto Insert = Pre->getFirstTerminator();
  if (Insert != Pre->end() &&
      (Insert->getOpcode() != V6Clang::JMP || Insert->getNumOperands() != 1 ||
       Insert->isBundled() ||
       std::next(Insert) != Pre->end()))
    return false;

  bool Changed = false;
  for (MachineInstr &MI : llvm::make_early_inc_range(*Header)) {
    if (MI.isTerminator())
      break;
    if ((MI.getOpcode() != V6Clang::MVIr && MI.getOpcode() != V6Clang::LXI) ||
        !MI.getOperand(1).isImm() || isO61PatchedImm(MI) ||
        MI.getPostInstrSymbol() || MI.isBundled() || MI.getNumOperands() != 2 ||
        !canHoistConstant(MI, Loop, TRI))
      continue;
    Register R = MI.getOperand(0).getReg();
    Pre->splice(Insert, Header, MI.getIterator());
    for (MachineBasicBlock *BB : Loop.blocks())
      BB->addLiveIn(R);
    Changed = true;
  }
  if (Changed) {
    for (MachineBasicBlock *BB : Loop.blocks())
      BB->sortUniqueLiveIns();
    recomputeLivenessFlags(*Pre);
    for (MachineBasicBlock *BB : Loop.blocks())
      recomputeLivenessFlags(*BB);
  }
  return Changed;
}

bool V6ClangRegValueForwarding::runOnMachineFunction(MachineFunction &MF) {
  if (DisableRegValueForwarding)
    return false;
  if (MF.empty())
    return false;

  TRI = MF.getSubtarget().getRegisterInfo();

  bool Changed = false;
  for (MachineBasicBlock &MBB : MF)
    if (forwardPatchSlots(MBB, *TRI)) {
      recomputeLivenessFlags(MBB);
      Changed = true;
    }

  // Per-block in/out states, keyed by MBB number.
  DenseMap<unsigned, StateMap> InState, OutState;
  DenseMap<unsigned, bool> Computed;

  // Iterate to fixpoint in reverse-post-order using a worklist.  Unvisited
  // predecessors are ignored in the meet (optimistic "must" init), so a
  // loop header retains a forward-edge equality until/unless the converged
  // back-edge actually breaks it.
  ReversePostOrderTraversal<MachineFunction *> RPOT(&MF);
  SmallVector<MachineBasicBlock *, 16> Worklist(RPOT.begin(), RPOT.end());

  // Defensive bound — a monotone worklist converges quickly, but never spin.
  unsigned Budget = (MF.size() + 4) * 8 + 64;

  unsigned Idx = 0;
  while (Idx < Worklist.size()) {
    if (Budget-- == 0)
      break;
    MachineBasicBlock *MBB = Worklist[Idx++];

    // Compute In = meet over already-computed predecessors.
    StateMap In;
    bool First = true;
    for (MachineBasicBlock *Pred : MBB->predecessors()) {
      if (!Computed.lookup(Pred->getNumber()))
        continue;
      if (First) {
        In = OutState[Pred->getNumber()];
        First = false;
      } else {
        meetInto(In, OutState[Pred->getNumber()]);
      }
    }

    StateMap Out = transfer(*MBB, In);

    unsigned N = MBB->getNumber();
    bool WasComputed = Computed.lookup(N);
    bool OutChanged = !WasComputed || Out != OutState[N];
    InState[N] = std::move(In);
    OutState[N] = std::move(Out);
    Computed[N] = true;

    if (OutChanged) {
      for (MachineBasicBlock *Succ : MBB->successors())
        Worklist.push_back(Succ);
    }
  }

  // Final transform pass: erase redundant moves using the converged In states.
  RemovedDefs Removed;
  for (MachineBasicBlock &MBB : MF)
    transfer(MBB, InState[MBB.getNumber()], &Removed);
  Changed |= !Removed.empty();
  while (!Removed.empty() && MF.getRegInfo().tracksLiveness()) {
    auto [Block, Reg] = Removed.pop_back_val();
    LivePhysRegs Live;
    computeLiveIns(Live, *Block);
    auto CoversReg = [this, Byte = Reg](const auto &LI) {
      return TRI->regsOverlap(Byte, LI.PhysReg);
    };
    if (Live.contains(Reg) && !llvm::any_of(Block->liveins(), CoversReg)) {
      Block->addLiveIn(Reg);
      Block->sortUniqueLiveIns();
      for (auto *Pred : Block->predecessors())
        Removed.emplace_back(Pred, Reg);
    }
    recomputeLivenessFlags(*Block);
  }

  if (!MF.getFunction().hasOptNone()) {
    auto &MLI = getAnalysis<MachineLoopInfo>();
    for (MachineBasicBlock &MBB : MF)
      if (MachineLoop *L = MLI.getLoopFor(&MBB))
        if (L->getHeader() == &MBB)
          Changed |= hoistLoopConstants(*L, *TRI);
    if (MF.getRegInfo().tracksLiveness())
      for (MachineBasicBlock &Block : MF) {
        Changed |= hoistSharedPatchReload(Block);
        Changed |= combinePatchedByteLoads(Block, *TRI);
      }
  }
  return Changed;
}

FunctionPass *llvm::createV6ClangRegValueForwardingPass() {
  return new V6ClangRegValueForwarding();
}
