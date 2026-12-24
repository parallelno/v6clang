//===-- V6ClangSpillForwarding.cpp - Post-RA spill/reload forwarding ------===//
//
// Part of the V6CLANG backend for LLVM.
//
// Forward private spill-slot values within a block before PEI. Lower
// single-use dynamic pair slots to balanced saves when SP is unobserved.
//
//===----------------------------------------------------------------------===//

#include "V6Clang.h"
#include "MCTargetDesc/V6ClangMCTargetDesc.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/CodeGen/LivePhysRegs.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/CodeGen/TargetInstrInfo.h"
#include "llvm/CodeGen/TargetRegisterInfo.h"
#include "llvm/CodeGen/TargetSubtargetInfo.h"
#include "llvm/IR/Function.h"
#include "llvm/Support/CommandLine.h"

#define DEBUG_TYPE "v6clang-spill-forwarding"

using namespace llvm;

static cl::opt<bool> DisableSpillForwarding(
    "v6clang-disable-spill-forwarding",
    cl::desc("Disable V6CLANG post-RA spill/reload forwarding"),
    cl::init(false), cl::Hidden);

namespace {

class V6ClangSpillForwarding : public MachineFunctionPass {
public:
  static char ID;
  V6ClangSpillForwarding() : MachineFunctionPass(ID) {}

  StringRef getPassName() const override {
    return "V6CLANG Spill/Reload Forwarding";
  }

  bool runOnMachineFunction(MachineFunction &MF) override;

private:
  const TargetInstrInfo *TII = nullptr;
  const TargetRegisterInfo *TRI = nullptr;

  bool processBlock(MachineBasicBlock &MBB);
  bool foldStackSaves(MachineFunction &MF);
};

} // end anonymous namespace

char V6ClangSpillForwarding::ID = 0;

static bool isSpill(unsigned Opc) {
  return Opc == V6Clang::V6CLANG_SPILL8 || Opc == V6Clang::V6CLANG_SPILL16;
}

static bool isReload(unsigned Opc) {
  return Opc == V6Clang::V6CLANG_RELOAD8 || Opc == V6Clang::V6CLANG_RELOAD16;
}

static bool isPair(unsigned Opc) {
  return Opc == V6Clang::V6CLANG_SPILL16 || Opc == V6Clang::V6CLANG_RELOAD16;
}

static bool isPrivateSlotAccess(const MachineInstr &MI) {
  if ((!isSpill(MI.getOpcode()) && !isReload(MI.getOpcode())) ||
      MI.getNumOperands() != 3 || MI.isBundled() ||
      MI.getPreInstrSymbol() || MI.getPostInstrSymbol() ||
      !MI.memoperands_empty() || !MI.getOperand(1).isFI() ||
      MI.getOperand(0).isUndef())
    return false;
  int FI = MI.getOperand(1).getIndex();
  return FI >= 0 && MI.getMF()->getFrameInfo().isSpillSlotObjectIndex(FI);
}

static bool isBarrier(const MachineInstr &MI) {
  return MI.isCall() || MI.isTerminator() || MI.isInlineAsm() || MI.isBundled() ||
         (MI.hasUnmodeledSideEffects() && MI.getOpcode() != V6Clang::MOVrr);
}

// Do not rely solely on RA's dead bit. Never infer a pair overwrite from
// a single byte def, or look past a read (including a tied/implicit use).
static bool overwritten(const MachineInstr &Reload,
                        const TargetRegisterInfo *TRI) {
  Register Dst = Reload.getOperand(0).getReg();
  auto I = std::next(Reload.getIterator());
  for (unsigned N = 0; I != Reload.getParent()->instr_end() && N < 16; ++I, ++N) {
    if (I->isDebugInstr())
      continue;
    if ((!isPrivateSlotAccess(*I) && isBarrier(*I)) ||
        I->readsRegister(Dst, TRI))
      return false;
    if (I->definesRegister(Dst, TRI))
      return true;
  }
  return false;
}

bool V6ClangSpillForwarding::processBlock(MachineBasicBlock &MBB) {
  // Keep all surviving copies: after a forwarded reload the original
  // source may be overwritten while the new destination remains available.
  struct Copies {
    bool Pair = false;
    SmallVector<Register, 3> Regs;
  };
  DenseMap<int, Copies> Avail;
  bool Changed = false;
  auto Invalidate = [&](const MachineInstr &MI) {
    for (auto &KV : Avail)
      llvm::erase_if(KV.second.Regs,
                     [&](Register R) { return MI.modifiesRegister(R, TRI); });
  };

  for (MachineInstr &MI : llvm::make_early_inc_range(MBB)) {
    if (MI.isDebugInstr())
      continue;
    if (!isPrivateSlotAccess(MI)) {
      if (isBarrier(MI) || MI.mayStore())
        Avail.clear();
      else
        Invalidate(MI);
      continue;
    }

    unsigned Opc = MI.getOpcode();
    int FI = MI.getOperand(1).getIndex();
    Register Reg = MI.getOperand(0).getReg();
    Copies &Slot = Avail[FI];
    if (Slot.Regs.empty() || Slot.Pair != isPair(Opc)) {
      Slot.Regs.clear();
      Slot.Pair = isPair(Opc);
    }

    if (isReload(Opc) && (MI.getOperand(0).isDead() || overwritten(MI, TRI))) {
      MI.eraseFromParent();
      Changed = true;
      continue;
    }
    if (llvm::is_contained(Slot.Regs, Reg)) {
      MI.eraseFromParent();
      Changed = true;
      continue;
    }
    if (isSpill(Opc)) {
      // A kill does not destroy the bits. Recompute it after forwarding
      // so PEI preserves a newly live source (notably H, L and HL).
      Slot.Regs.clear();
      Slot.Regs.push_back(Reg);
      continue;
    }

    Invalidate(MI);
    if (!Slot.Regs.empty()) {
      Register Src = Slot.Regs.front();
      auto Move = [&](Register D, Register S) {
        BuildMI(MBB, MI, MI.getDebugLoc(), TII->get(V6Clang::MOVrr), D).addReg(S);
      };
      if (Slot.Pair) {
        for (unsigned Sub : {V6Clang::sub_lo, V6Clang::sub_hi})
          Move(TRI->getSubReg(Reg, Sub), TRI->getSubReg(Src, Sub));
      } else {
        Move(Reg, Src);
      }
      MI.eraseFromParent();
      Changed = true;
    }
    Slot.Regs.push_back(Reg);
  }
  return Changed;
}

// A dynamic SPILL16/RELOAD16 expands to two address calculations plus
// memory traffic and possibly scratch saves. A private slot with exactly
// these two references can instead live on the hardware stack. Match
// inside-out; any other frame access or SP observer abandons open saves.
bool V6ClangSpillForwarding::foldStackSaves(MachineFunction &MF) {
  MachineFrameInfo &Frame = MF.getFrameInfo();
  DenseMap<int, unsigned> Refs;
  DenseSet<int> ReadSlots;
  for (const MachineBasicBlock &MBB : MF)
    for (const MachineInstr &MI : MBB.instrs())
      for (const MachineOperand &MO : MI.operands())
        if (MO.isFI()) {
          ++Refs[MO.getIndex()];
          if (!isSpill(MI.getOpcode()) || !isPrivateSlotAccess(MI))
            ReadSlots.insert(MO.getIndex());
        }

  bool Changed = false;
  for (MachineBasicBlock &MBB : MF) {
    SmallVector<MachineInstr *, 4> Saves;
    bool Local = false;
    for (MachineInstr &MI : llvm::make_early_inc_range(MBB)) {
      if (MI.isDebugInstr())
        continue;
      // Forwarding can leave only writes. Eliminate these before selecting
      // patch sites, retaining any slot with a non-spill use (including DBG).
      if (isSpill(MI.getOpcode()) && isPrivateSlotAccess(MI) &&
          !ReadSlots.contains(MI.getOperand(1).getIndex())) {
        MI.eraseFromParent();
        Local = true;
        continue;
      }
      if (isPair(MI.getOpcode()) && isPrivateSlotAccess(MI)) {
        int FI = MI.getOperand(1).getIndex();
        // Static slots have size zero. Do not introduce dynamic saves for
        // those, or remove slots with other references (including debug).
        if (Refs.lookup(FI) == 2 && Frame.getObjectSize(FI) == 2) {
          if (isSpill(MI.getOpcode())) {
            Saves.push_back(&MI);
            continue;
          }
          if (!Saves.empty() && Saves.back()->getOperand(1).getIndex() == FI) {
            MachineInstr *Save = Saves.pop_back_val();
            BuildMI(MBB, *Save, Save->getDebugLoc(), TII->get(V6Clang::PUSH))
                .addReg(Save->getOperand(0).getReg());
            BuildMI(MBB, MI, MI.getDebugLoc(), TII->get(V6Clang::POP),
                    MI.getOperand(0).getReg());
            Save->eraseFromParent();
            MI.eraseFromParent();
            Frame.RemoveStackObject(FI);
            Local = true;
            continue;
          }
        }
      }
      if (isBarrier(MI) || MI.mayLoadOrStore() || MI.isPseudo() ||
          MI.readsRegister(V6Clang::SP, TRI) ||
          MI.modifiesRegister(V6Clang::SP, TRI) ||
          llvm::any_of(MI.operands(), [](const MachineOperand &MO) {
            return MO.isFI();
          }))
        Saves.clear();
    }
    if (Local) {
      recomputeLivenessFlags(MBB);
      Changed = true;
    }
  }
  return Changed;
}

bool V6ClangSpillForwarding::runOnMachineFunction(MachineFunction &MF) {
  if (DisableSpillForwarding || !MF.getRegInfo().tracksLiveness())
    return false;

  TII = MF.getSubtarget().getInstrInfo();
  TRI = MF.getSubtarget().getRegisterInfo();

  bool Changed = false;
  for (MachineBasicBlock &MBB : MF)
    if (processBlock(MBB)) {
      recomputeLivenessFlags(MBB);
      Changed = true;
    }

  if (!MF.getFunction().hasOptNone() && MF.getFrameInfo().getObjectIndexEnd())
    Changed |= foldStackSaves(MF);
  return Changed;
}

FunctionPass *llvm::createV6ClangSpillForwardingPass() {
  return new V6ClangSpillForwarding();
}
