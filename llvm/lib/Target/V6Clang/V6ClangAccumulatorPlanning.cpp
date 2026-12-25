//===-- V6ClangAccumulatorPlanning.cpp - Minimize A register traffic ----------===//
//
// Part of the V6CLANG backend for LLVM.
//
// Shorten accumulator live ranges before register allocation. Redundant
// physical moves are handled later by V6ClangRegValueForwarding.
//
//===----------------------------------------------------------------------===//

#include "V6Clang.h"
#include "V6ClangRegisterInfo.h"
#include "MCTargetDesc/V6ClangMCTargetDesc.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallSet.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/CodeGen/TargetInstrInfo.h"
#include "llvm/CodeGen/TargetSubtargetInfo.h"
#include "V6ClangISelLowering.h"
#include "llvm/Support/CommandLine.h"

using namespace llvm;

#define DEBUG_TYPE "v6clang-acc-planning"

static cl::opt<bool> DisableAccPlanning(
    "v6clang-disable-acc-planning",
    cl::desc("Disable V6CLANG accumulator planning pass"),
    cl::init(false), cl::Hidden);

namespace {

class V6ClangAccumulatorPlanning : public MachineFunctionPass {
public:
  static char ID;
  V6ClangAccumulatorPlanning() : MachineFunctionPass(ID) {}

  StringRef getPassName() const override {
    return "V6CLANG Accumulator Planning";
  }

  bool runOnMachineFunction(MachineFunction &MF) override;
};

} // end anonymous namespace

char V6ClangAccumulatorPlanning::ID = 0;
static RegisterPass<V6ClangAccumulatorPlanning> PlanningPass(
  DEBUG_TYPE, "V6CLANG Accumulator Planning", false, false);

// Match a dense record written through a single pointer PHI. SelectionDAG
// may schedule the independent fields in reverse order. Thread one pointer
// through the stores instead of keeping multiple base+offset pairs live.
static bool streamRecordStores(MachineBasicBlock &MBB, const TargetInstrInfo &TII) {
  MachineFunction &MF = *MBB.getParent();
  auto &MRI = MF.getRegInfo();
  if (!MBB.isSuccessor(&MBB) || MF.getFunction().hasOptSize() ||
      MF.getFunction().hasOptNone() || !MRI.isSSA())
    return false;

  auto Def = [&](Register R) -> MachineInstr * {
    return R.isVirtual() ? MRI.getVRegDef(R) : nullptr;
  };
  auto Constant = [&](Register R, unsigned Opc) -> int64_t {
    auto *MI = Def(R);
    if (!MI || MI->getOpcode() != Opc || !MI->getOperand(1).isImm())
      return -1;
    return MI->getOperand(1).getImm();
  };
  struct Field {
    MachineInstr *Store;
    Register Value;
    unsigned Offset;
    unsigned Width;
  };
  SmallVector<Field, 4> Fields;
  Register Base;
  MachineInstr *Advance = nullptr;
  for (MachineInstr &MI : MBB) {
    unsigned Op = MI.getOpcode();
    if (Op == V6Clang::V6CLANG_ADD16 && Base &&
        MI.getOperand(1).getReg() == Base) {
      Advance = &MI;
      break;
    }
    if (Op != V6Clang::V6CLANG_STORE16_P && Op != V6Clang::V6CLANG_STORE8_P) {
      if (!Fields.empty() && Op != V6Clang::V6CLANG_BUILD_PAIR &&
          Op != V6Clang::V6CLANG_INX16 && Op != V6Clang::V6CLANG_DAD &&
          !MI.isDebugInstr())
        return false;
      continue;
    }
    if (!MI.hasOneMemOperand() || !MI.memoperands().front()->isUnordered() ||
        MI.getOperand(0).getSubReg() || MI.getOperand(1).getSubReg() ||
        MI.memoperands().front()->isAtomic() || Fields.size() == 4)
      return false;
    Register Addr = MI.getOperand(1).getReg();
    auto *A = Def(Addr);
    if (!A)
      return false;
    int64_t Offset = 0;
    if (A->getOpcode() == V6Clang::V6CLANG_INX16 ||
        A->getOpcode() == V6Clang::V6CLANG_DAD) {
      Offset = A->getOpcode() == V6Clang::V6CLANG_INX16
                   ? A->getOperand(2).getImm()
                   : Constant(A->getOperand(2).getReg(), V6Clang::LXI);
      Addr = A->getOperand(1).getReg();
    }
    if (Offset < 0 || Offset > 7 || (Base && Base != Addr))
      return false;
    Base = Addr;
    Register Val = MI.getOperand(0).getReg();
    unsigned Width = Op == V6Clang::V6CLANG_STORE16_P ? 2 : 1;
    if (Width == 2) {
      auto *Pair = Def(Val);
      if (!Pair || Pair->getOpcode() != V6Clang::V6CLANG_BUILD_PAIR ||
          Pair->getOperand(1).getSubReg() || Pair->getOperand(2).getSubReg() ||
          Constant(Pair->getOperand(2).getReg(), V6Clang::MVIr) != 0)
        return false;
      Val = Pair->getOperand(1).getReg();
    }
    if (!Val.isVirtual())
      return false;
    Fields.push_back({&MI, Val, unsigned(Offset), Width});
  }
  if (!Advance || !Advance->registerDefIsDead(V6Clang::FLAGS) ||
      Fields.size() < 2 || !Def(Base) || !Def(Base)->isPHI() ||
      Def(Base)->getParent() != &MBB || !Advance->getOperand(0).getReg().isVirtual() ||
      !Def(Base)->readsRegister(Advance->getOperand(0).getReg()))
    return false;
  llvm::sort(Fields, [](const Field &A, const Field &B) { return A.Offset < B.Offset; });
  unsigned Size = 0;
  for (const Field &F : Fields) {
    if (F.Offset != Size)
      return false;
    Size += F.Width;
  }
  if (Constant(Advance->getOperand(2).getReg(), V6Clang::LXI) != Size)
    return false;

  SmallVector<Register, 8> Producers;
  Register Ptr = Base;
  MRI.clearKillFlags(Base);
  for (const Field &F : Fields) {
    MRI.clearKillFlags(F.Value);
    auto DL = F.Store->getDebugLoc();
    for (unsigned Byte = 0; Byte < F.Width; ++Byte) {
      auto Store = BuildMI(MBB, *Advance, DL, TII.get(Byte ? V6Clang::V6CLANG_STORE8_IMM_P
                                                           : V6Clang::V6CLANG_STORE8_P));
      if (Byte)
        Store.addImm(0);
      else
        Store.addReg(F.Value);
      Store.addReg(Ptr).addMemOperand(
          MF.getMachineMemOperand(F.Store->memoperands().front(), Byte, 1));
      Register Next = MRI.createVirtualRegister(MRI.getRegClass(Base));
      BuildMI(MBB, *Advance, DL, TII.get(V6Clang::V6CLANG_INX16), Next)
          .addReg(Ptr).addImm(1);
      Ptr = Next;
    }
    if (F.Width == 2)
      Producers.push_back(F.Store->getOperand(0).getReg());
    if (F.Offset)
      Producers.push_back(F.Store->getOperand(1).getReg());
    F.Store->eraseFromParent();
  }
  MRI.replaceRegWith(Advance->getOperand(0).getReg(), Ptr);
  Advance->eraseFromParent();
  // Generic DCE treats the target's BUILD_PAIR and DAD pseudos as
  // potential side effects. Drop just the now-unused matched producers.
  for (Register R : Producers) {
    MachineInstr *MI = Def(R);
    if (MI && MRI.use_nodbg_empty(R) &&
        (MI->getOpcode() != V6Clang::V6CLANG_DAD ||
         MI->registerDefIsDead(V6Clang::FLAGS))) {
      MRI.markUsesInDebugValueAsUndef(R);
      MI->eraseFromParent();
    }
  }
  return true;
}

static void formCursorDistance(MachineBasicBlock &Loop, Register Step,
                               const TargetInstrInfo &TII) {
  if (Loop.pred_size() != 2)
    return;
  MachineBasicBlock *Pre = *Loop.pred_begin();
  if (Pre == &Loop)
    Pre = *std::next(Loop.pred_begin());
  if (Pre == &Loop || Pre->succ_size() != 1)
    return;
  SmallVector<MachineInstr *, 3> Ops;
  for (MachineInstr &MI : *Pre) {
    if (MI.isTerminator())
      break;
    if (!MI.isDebugInstr())
      Ops.push_back(&MI);
    if (Ops.size() > 3)
      return;
  }
  if (Ops.size() != 3 || Ops[0]->getOpcode() != V6Clang::V6CLANG_SHL16_DAD ||
      Ops[1]->getOpcode() != V6Clang::V6CLANG_SUB16 ||
      Ops[2]->getOpcode() != V6Clang::V6CLANG_ADD16)
    return;
  auto &MRI = Loop.getParent()->getRegInfo();
  for (MachineInstr *MI : Ops) {
    if (!MI->getOperand(0).getReg().isVirtual() ||
        llvm::any_of(MI->operands(), [](const MachineOperand &Op) {
          return Op.isReg() && (Op.getSubReg() || Op.isUndef());
        }))
      return;
  }
  auto &Shift = *Ops[0];
  auto &Sub = *Ops[1];
  auto &Add = *Ops[2];
  Register Index = Shift.getOperand(0).getReg();
  Register Bound = Sub.getOperand(1).getReg();
  Register Distance = Sub.getOperand(0).getReg();
  Register Base = Add.getOperand(2).getReg();
  Register Cursor = Add.getOperand(0).getReg();
  auto FeedsLoop = [&](Register Reg) {
    if (!MRI.hasOneNonDBGUse(Reg))
      return false;
    auto User = MRI.use_instr_nodbg_begin(Reg);
    return User->isPHI() && User->getParent() == &Loop;
  };
  if (!Bound.isVirtual() || !Base.isVirtual() || !FeedsLoop(Distance) ||
      !FeedsLoop(Cursor))
    return;
  auto *Limit = MRI.getVRegDef(Bound);
  auto *Start = MRI.getVRegDef(Base);
  if (!Limit || !Start || Limit->getOpcode() != V6Clang::LXI ||
      Start->getOpcode() != V6Clang::LXI)
    return;
  const MachineOperand &Last = Limit->getOperand(1);
  const MachineOperand &Addr = Start->getOperand(1);
  if (Shift.getOperand(1).getReg() != Step || Shift.getOperand(2).getImm() != 1 ||
      !Last.isImm() || Last.getTargetFlags() || !isUInt<15>(Last.getImm()) ||
      !Addr.isGlobal() || Addr.getTargetFlags() || Addr.getOffset() ||
      Addr.getGlobal()->getAddressSpace() != 0 ||
      Sub.getOperand(2).getReg() != Index || Add.getOperand(1).getReg() != Index ||
      std::distance(MRI.use_nodbg_begin(Index), MRI.use_nodbg_end()) != 2 ||
      !Add.registerDefIsDead(V6Clang::FLAGS) || !Add.registerDefIsDead(V6Clang::A))
    return;

  Register Mid = MRI.createVirtualRegister(&V6Clang::GR16RegClass);
  auto DL = Add.getDebugLoc();
  BuildMI(*Pre, Add, DL, TII.get(V6Clang::V6CLANG_DAD), Mid)
      .addReg(Base).addReg(Step);
  BuildMI(*Pre, Add, DL, TII.get(V6Clang::V6CLANG_DAD), Cursor)
      .addReg(Mid).addReg(Step);
  BuildMI(*Pre, Add, DL, TII.get(V6Clang::V6CLANG_RSUB16_ADDR), Distance)
      .addReg(Cursor).addGlobalAddress(Addr.getGlobal(), Last.getImm());
  MRI.clearKillFlags(Step);
  MRI.markUsesInDebugValueAsUndef(Index);
  for (MachineInstr *MI : Ops)
    MI->eraseFromParent();
}

// SUB16 ends with SBB and a flag-preserving MOV. In a distance loop,
// schedule it after the independent store and pointer advance so its
// borrow can replace the compare without keeping the old distance live.
static bool foldDistanceBranch(MachineBasicBlock &MBB, MachineInstr &Br,
                               const TargetInstrInfo &TII) {
  if (Br.getOpcode() != V6Clang::V6CLANG_BR_CC16 || !MBB.isSuccessor(&MBB) ||
      !MBB.getParent()->getRegInfo().isSSA() ||
      !Br.getOperand(0).getReg().isVirtual() || !Br.getOperand(1).getReg().isVirtual() ||
      Br.getOperand(0).getSubReg() || Br.getOperand(1).getSubReg() ||
      !Br.registerDefIsDead(V6Clang::FLAGS))
    return false;
  int64_t CC = Br.getOperand(2).getImm();
  if (CC != V6ClangCC::COND_C && CC != V6ClangCC::COND_NC)
    return false;
  MachineInstr *Sub = nullptr;
  for (MachineInstr &MI : MBB) {
    if (&MI == &Br)
      break;
    if (MI.isPHI() || MI.isDebugInstr())
      continue;
    if (MI.getOpcode() == V6Clang::V6CLANG_SUB16 && !Sub &&
        MI.registerDefIsDead(V6Clang::FLAGS) &&
        !MI.getOperand(1).getSubReg() && !MI.getOperand(2).getSubReg() &&
        MI.getOperand(1).getReg() == Br.getOperand(0).getReg() &&
        MI.getOperand(2).getReg() == Br.getOperand(1).getReg()) {
      Sub = &MI;
      continue;
    }
    if (MI.getOpcode() != V6Clang::V6CLANG_STORE8_IMM_P &&
        MI.getOpcode() != V6Clang::V6CLANG_ADD16)
      return false;
    if (Sub && MI.readsRegister(Sub->getOperand(0).getReg()))
      return false;
  }
  if (!Sub || !Sub->getOperand(0).getReg().isVirtual())
    return false;
  formCursorDistance(MBB, Br.getOperand(1).getReg(), TII);
  MBB.splice(Br.getIterator(), &MBB, Sub->getIterator());
  Sub->clearRegisterDeads(V6Clang::FLAGS);
  BuildMI(MBB, Br, Br.getDebugLoc(), TII.get(V6Clang::V6CLANG_BRCOND))
      .addMBB(Br.getOperand(3).getMBB()).addImm(CC);
  Br.eraseFromParent();
  return true;
}

static bool hasLiveThroughValue(const MachineInstr &LastUpdate) {
  SmallSet<Register, 8> Defined;
  const MachineBasicBlock *Block = LastUpdate.getParent();
  const MachineBasicBlock *Pred = nullptr;
  auto Pos = std::next(LastUpdate.getIterator());
  unsigned Budget = 128;
  for (;;) {
    for (; Pos != Block->instr_end(); ++Pos) {
      if (!Budget--)
        return true;
      if (Pos->isDebugInstr())
        continue;
      if (Pos->isPHI()) {
        for (unsigned Index = 1; Index < Pos->getNumOperands(); Index += 2)
          if (Pos->getOperand(Index + 1).getMBB() == Pred &&
              !Defined.contains(Pos->getOperand(Index).getReg()))
            return true;
      } else {
        for (const auto &Use : Pos->uses())
          if (Use.isReg() && Use.getReg().isVirtual() && Use.readsReg() &&
              !Defined.contains(Use.getReg()))
            return true;
      }
      for (const auto &Def : Pos->defs())
        if (Def.getReg().isVirtual())
          Defined.insert(Def.getReg());
    }
    if (Block->succ_empty())
      return false;
    if (Block->succ_size() != 1 || !Budget--)
      return true;
    Pred = Block;
    Block = *Block->succ_begin();
    Pos = Block->instr_begin();
  }
}

static bool scheduleWordSource(MachineInstr &Update, MachineRegisterInfo &MRI,
                               const TargetInstrInfo &TII) {
  auto &MBB = *Update.getParent();
  auto Pos = std::next(Update.getIterator());
  auto Take = [&](unsigned Opcode) -> MachineInstr * {
    if (Pos == MBB.instr_end() || Pos->getOpcode() != Opcode)
      return nullptr;
    return &*Pos++;
  };
  auto *Distance = Take(V6Clang::LXI);
  auto *Address = Take(V6Clang::V6CLANG_DAD);
  auto *Load = Take(V6Clang::V6CLANG_LOAD16_P);
  auto *Step = Take(V6Clang::V6CLANG_INX16);
  auto *Pointer = Take(TargetOpcode::COPY);
  auto *Operand = Take(TargetOpcode::COPY);
  auto *Second = Take(V6Clang::V6CLANG_UPDATE16_P);
  if (!Distance || !Address || !Load || !Step || !Pointer || !Operand || !Second ||
      !Distance->getOperand(1).isImm() || Distance->getOperand(1).getTargetFlags() ||
      !Load->hasOneMemOperand() || !Update.getOperand(1).getReg().isVirtual() ||
      !Load->memoperands().front()->isUnordered() || Load->memoperands().front()->isAtomic() ||
      !Address->registerDefIsDead(V6Clang::FLAGS) || !Update.registerDefIsDead(V6Clang::FLAGS) ||
      !Update.registerDefIsDead(V6Clang::A) || Step->getOperand(2).getImm() != 2)
    return false;
  auto Follows = [&](MachineInstr *Producer, MachineInstr *Consumer, unsigned Index) {
    Register Reg = Producer->getOperand(0).getReg();
    return Reg.isVirtual() && MRI.hasOneNonDBGUse(Reg) &&
           !Consumer->getOperand(Index).getSubReg() && Consumer->getOperand(Index).getReg() == Reg;
  };
  if (!Follows(Distance, Address, 2) || !Follows(Address, Load, 1) ||
      !Follows(Load, Operand, 1) || !Follows(Step, Pointer, 1) ||
      !Follows(Pointer, Second, 0) || !Follows(Operand, Second, 1))
    return false;
  Register Addr = Update.getOperand(0).getReg();
  Register Base = Address->getOperand(1).getReg();
  if (!Addr.isVirtual() || !Base.isVirtual() || !MRI.hasOneNonDBGUse(Addr) ||
      Step->getOperand(1).getReg() != Base || !MRI.hasOneNonDBGUse(Update.getOperand(1).getReg()))
    return false;
  auto *Copy = MRI.getVRegDef(Addr);
  if (!Copy || !Copy->isCopy() || Copy->getOperand(1).getReg() != Base ||
      Copy->getOperand(1).getSubReg() || Address->getOperand(1).getSubReg() ||
      Step->getOperand(1).getSubReg())
    return false;
  uint16_t Offset = Distance->getOperand(1).getImm();
  if (Offset < 4 || Offset == UINT16_MAX)
    return false;
  MachineInstr *FirstAddress = nullptr;
  for (auto &Use : MRI.use_nodbg_instructions(Base)) {
    if (&Use == Copy || &Use == Step || &Use == Address)
      continue;
    if (FirstAddress || Use.getParent() != &MBB || Use.getOpcode() != V6Clang::V6CLANG_DAD ||
        Use.getOperand(1).getReg() != Base || Use.getOperand(1).getSubReg())
      return false;
    FirstAddress = &Use;
  }
  if (!FirstAddress || !FirstAddress->getOperand(2).getReg().isVirtual())
    return false;
  auto *FirstOffset = MRI.getVRegDef(FirstAddress->getOperand(2).getReg());
  if (!FirstOffset || FirstOffset->getOpcode() != V6Clang::LXI ||
      !FirstOffset->getOperand(1).isImm() || FirstOffset->getOperand(1).getTargetFlags())
    return false;
  uint16_t Start = FirstOffset->getOperand(1).getImm();
  int Stride = int(Offset) - int(Start);
  if (Start < 4 || Start == UINT16_MAX || (Stride != 2 && Stride != -2))
    return false;
  auto FirstLoad = std::next(FirstAddress->getIterator());
  auto *FirstValue = MRI.getVRegDef(Update.getOperand(1).getReg());
  if (FirstLoad == MBB.instr_end() || FirstLoad->getOpcode() != V6Clang::V6CLANG_LOAD16_P ||
      !FirstValue || !FirstValue->isCopy() || !Follows(FirstAddress, &*FirstLoad, 1) ||
      !Follows(&*FirstLoad, FirstValue, 1) || hasLiveThroughValue(*Second))
    return false;
  Register Source = FirstAddress->getOperand(0).getReg();
  MRI.clearKillFlags(Source);
  unsigned Advance = Stride > 0 ? V6Clang::V6CLANG_INX16 : V6Clang::V6CLANG_DCX16;
  BuildMI(MBB, Update, Address->getDebugLoc(), TII.get(Advance),
          Address->getOperand(0).getReg()).addReg(Source).addImm(2);
  MBB.splice(Update.getIterator(), &MBB, Load->getIterator());
  MRI.markUsesInDebugValueAsUndef(Distance->getOperand(0).getReg());
  Address->eraseFromParent();
  Distance->eraseFromParent();
  return true;
}

static bool advanceWordUpdates(MachineBasicBlock &MBB, const TargetInstrInfo &TII) {
  auto &MRI = MBB.getParent()->getRegInfo();
  if (!MRI.isSSA())
    return false;
  auto Def = [&](Register Reg) -> MachineInstr * {
    return Reg.isVirtual() ? MRI.getVRegDef(Reg) : nullptr;
  };
  auto Displacement = [&](const MachineInstr &MI) -> int64_t {
    if (MI.getOpcode() == V6Clang::V6CLANG_INX16)
      return MI.getOperand(2).getImm();
    if (MI.getOpcode() == V6Clang::V6CLANG_DAD && MI.registerDefIsDead(V6Clang::FLAGS)) {
      auto *Imm = Def(MI.getOperand(2).getReg());
        if (Imm && Imm->getOpcode() == V6Clang::LXI && Imm->getOperand(1).isImm() &&
          !Imm->getOperand(1).getTargetFlags())
        return Imm->getOperand(1).getImm();
    }
    return -1;
  };
  bool Changed = false;
  for (auto It = MBB.instr_begin(); It != MBB.instr_end();) {
    MachineInstr &Update = *It++;
    if (Update.getOpcode() != V6Clang::V6CLANG_UPDATE16_P)
      continue;
    Changed |= scheduleWordSource(Update, MRI, TII);
    It = std::next(Update.getIterator());
    auto Next = It;
    if (Next != MBB.instr_end() && Next->getOpcode() == V6Clang::LXI)
      ++Next;
    if (Next == MBB.instr_end() || Displacement(*Next) < 2 || Next->getOperand(1).getSubReg())
      continue;
    Register Addr = Update.getOperand(0).getReg();
    if (!Addr.isVirtual() || !MRI.hasOneNonDBGUse(Addr))
      continue;
    Register Base = Addr;
    auto *Copy = Def(Base);
    if (Copy && Copy->isCopy() && !Copy->getOperand(1).getSubReg())
      Base = Copy->getOperand(1).getReg();
    if (!Base.isVirtual())
      continue;
    int64_t Offset = 0;
    if (Base != Next->getOperand(1).getReg()) {
      auto *Start = Def(Base);
      if (!Start || (Offset = Displacement(*Start)) < 0 || Start->getOperand(1).getSubReg() ||
          Start->getOperand(1).getReg() != Next->getOperand(1).getReg())
        continue;
    }
    if (Offset + 2 != Displacement(*Next))
      continue;
    Register Result = Next->getOperand(0).getReg();
    if (!Result.isVirtual() || !MRI.constrainRegClass(Result, &V6Clang::GR16PtrRegClass))
      continue;
    BuildMI(MBB, Update, Update.getDebugLoc(), TII.get(V6Clang::V6CLANG_UPDATE16_NEXT), Result)
        .add(Update.getOperand(0)).add(Update.getOperand(1)).add(Update.getOperand(2))
        .cloneMemRefs(Update);
    It = std::next(Next);
    Next->eraseFromParent();
    Update.eraseFromParent();
    Changed = true;
  }
  return Changed;
}

using WordOrder = SmallVector<MachineInstr *, 32>;

static bool scheduleWords(MachineBasicBlock &MBB, MachineRegisterInfo &MRI,
                          const WordOrder &Original, MachineBasicBlock::iterator End) {
  if (Original.size() < 4 || Original.size() > 64)
    return false;
  auto IsWord = [&](Register Reg) {
    return V6Clang::GR16RegClass.hasSubClassEq(MRI.getRegClass(Reg));
  };
  SmallPtrSet<MachineInstr *, 32> Region(Original.begin(), Original.end());
  SmallSet<Register, 8> Inputs;
  DenseMap<Register, unsigned> Uses;
  for (auto *MI : Original)
    for (const auto &Use : MI->explicit_uses()) {
      Register Reg = Use.getReg();
      ++Uses[Reg];
      if (IsWord(Reg) && !Region.contains(MRI.getVRegDef(Reg)))
        Inputs.insert(Reg);
    }
  if (Inputs.size() <= 3)
    return false;

  auto Cost = [&](const WordOrder &Sequence) {
    auto Remaining = Uses;
    SmallVector<Register, 4> Resident;
    unsigned Evictions = 0;
    auto Touch = [&](Register Reg) {
      if (!IsWord(Reg))
        return;
      auto Found = llvm::find(Resident, Reg);
      if (Found != Resident.end())
        Resident.erase(Found);
      if (MRI.getRegClass(Reg) == &V6Clang::GR16PtrRegClass) {
        auto Other = llvm::find_if(Resident, [&](Register Live) {
          return MRI.getRegClass(Live) == &V6Clang::GR16PtrRegClass;
        });
        if (Other != Resident.end()) {
          Resident.erase(Other);
          ++Evictions;
        }
      }
      Resident.push_back(Reg);
      if (Resident.size() > 3) {
        Resident.erase(Resident.begin());
        ++Evictions;
      }
    };
    for (auto *MI : Sequence) {
      for (const auto &Use : MI->explicit_uses())
        Touch(Use.getReg());
      for (const auto &Use : MI->explicit_uses())
        --Remaining[Use.getReg()];
      llvm::erase_if(Resident, [&](Register Reg) { return !Remaining.lookup(Reg); });
      Touch(MI->getOperand(0).getReg());
      if (!Resident.empty() && !Remaining.lookup(Resident.back()))
        Resident.pop_back();
    }
    return Evictions;
  };
  WordOrder Best = Original;
  unsigned BestCost = Cost(Best);
  WordOrder Roots;
  for (auto *MI : Original)
    if (llvm::none_of(MRI.use_nodbg_instructions(MI->getOperand(0).getReg()),
                      [&](MachineInstr &User) { return Region.contains(&User); }))
      Roots.push_back(MI);
  for (bool Reverse : {true, false}) {
    if (!BestCost)
      break;
    WordOrder Candidate;
    auto Pending = Region;
    auto Visit = [&](auto &Self, MachineInstr *MI) -> void {
      if (!MI || !Pending.erase(MI))
        return;
      for (auto &Use : MI->explicit_uses())
        Self(Self, MRI.getVRegDef(Use.getReg()));
      Candidate.push_back(MI);
    };
    for (unsigned Index = 0; Index < Roots.size(); ++Index) {
      auto *Root = Roots[Reverse ? Roots.size() - Index - 1 : Index];
      if (IsWord(Root->getOperand(0).getReg()))
        Visit(Visit, Root);
    }
    for (auto *Root : Roots)
      Visit(Visit, Root);
    unsigned Score = Cost(Candidate);
    if (Score < BestCost) {
      BestCost = Score;
      Best = Candidate;
    }
  }
  if (Best == Original)
    return false;
  for (auto *MI : Best) {
    for (auto &Use : MI->explicit_uses())
      Use.setIsKill(false);
    MBB.splice(End, &MBB, MI->getIterator());
  }
  return true;
}

static bool planWordTraversal(MachineBasicBlock &MBB, MachineRegisterInfo &MRI) {
  if (!MRI.isSSA())
    return false;
  WordOrder Region;
  bool Changed = false;
  for (auto Pos = MBB.getFirstNonPHI(); Pos != MBB.end(); ++Pos) {
    unsigned Opc = Pos->getOpcode();
    bool Arithmetic = Opc == V6Clang::V6CLANG_ADD16 || Opc == V6Clang::V6CLANG_XOR16 ||
                      Opc == V6Clang::V6CLANG_XOR_SWAP16 || Opc == V6Clang::V6CLANG_ROTL16_1 ||
                      Opc == V6Clang::V6CLANG_BUILD_PAIR || Opc == V6Clang::INRr;
    if (Arithmetic && !Pos->isBundled() && !Pos->getPreInstrSymbol() &&
        !Pos->getPostInstrSymbol() && llvm::all_of(Pos->operands(), [](const MachineOperand &Op) {
          return Op.isReg() && (Op.isImplicit() ? Op.isDef() && Op.isDead() && Op.getReg().isPhysical()
                                               : Op.getReg().isVirtual() && !Op.isUndef());
        })) {
      if (Region.size() <= 64)
        Region.push_back(&*Pos);
      continue;
    }
    Changed |= scheduleWords(MBB, MRI, Region, Pos);
    Region.clear();
  }
  return Changed | scheduleWords(MBB, MRI, Region, MBB.end());
}

static bool planPageReduction(MachineBasicBlock &MBB, MachineRegisterInfo &MRI,
                              const TargetInstrInfo &TII) {
  if (!MRI.isSSA() || !MBB.isSuccessor(&MBB))
    return false;
  auto Def = [&](Register Reg) -> MachineInstr * {
    return Reg.isVirtual() ? MRI.getVRegDef(Reg) : nullptr;
  };
  for (auto &Phi : MBB.phis()) {
    if (Phi.getNumOperands() != 5 || MRI.getRegClass(Phi.getOperand(0).getReg()) !=
                                         &V6Clang::GR16RegClass)
      continue;
    unsigned Edge = Phi.getOperand(2).getMBB() == &MBB ? 1 : 3;
    if (Phi.getOperand(Edge + 1).getMBB() != &MBB)
      continue;
    Register Sum = Phi.getOperand(Edge).getReg();
    SmallVector<MachineInstr *, 8> Pairs;
    unsigned Pages = 0;
    while (Sum != Phi.getOperand(0).getReg()) {
      auto *Add = Def(Sum);
      if (!Add || Add->getParent() != &MBB || Add->getOpcode() != V6Clang::V6CLANG_ADD16 ||
          MRI.getRegClass(Sum) != &V6Clang::GR16RegClass ||
          (!Pairs.empty() && !MRI.hasOneNonDBGUse(Sum)))
        break;
      auto *Pair = Def(Add->getOperand(2).getReg());
      if (!Pair || Pair->getOpcode() != V6Clang::V6CLANG_BUILD_PAIR ||
          Pair->getParent() != &MBB || Pair->getOperand(2).getSubReg())
        break;
      auto *Zero = Def(Pair->getOperand(2).getReg());
      if (!Zero || Zero->getOpcode() != V6Clang::MVIr || !Zero->getOperand(1).isImm() ||
          Zero->getOperand(1).getImm() || Zero->getOperand(1).getTargetFlags())
        break;
      auto *Load = Def(Pair->getOperand(1).getReg());
        if (!Load || Load->getOpcode() != V6Clang::V6CLANG_LOAD8_P || Load->getParent() != &MBB ||
          !MRI.hasOneNonDBGUse(Load->getOperand(0).getReg()) ||
          !MRI.hasOneNonDBGUse(Pair->getOperand(0).getReg()))
        break;
      auto *Address = Def(Load->getOperand(1).getReg());
      Pages += Address && Address->getOpcode() == V6Clang::V6CLANG_PAGE_ADDR;
      Pairs.push_back(Pair);
      Sum = Add->getOperand(1).getReg();
    }
    if (Sum != Phi.getOperand(0).getReg() || Pages < 2 || !MRI.hasOneNonDBGUse(Sum))
      continue;
    for (auto *Pair : Pairs) {
      BuildMI(MBB, *Pair, Pair->getDebugLoc(), TII.get(V6Clang::V6CLANG_PAGE_ADDR))
          .add(Pair->getOperand(0)).add(Pair->getOperand(1)).addImm(0);
      Pair->eraseFromParent();
    }
    return true;
  }
  return false;
}

static bool reuseDoubleZero(MachineBasicBlock &MBB, MachineRegisterInfo &MRI) {
  auto Branch = MBB.getFirstTerminator();
  if (!MRI.isSSA() || Branch == MBB.end() ||
      Branch->getOpcode() != V6Clang::V6CLANG_BRCOND ||
      (Branch->getOperand(1).getImm() != V6ClangCC::COND_Z &&
       Branch->getOperand(1).getImm() != V6ClangCC::COND_NZ))
    return false;
  auto Pos = Branch;
  while (Pos != MBB.begin() && std::prev(Pos)->isCopy()) {
    --Pos;
    if (Pos->getNumOperands() != 2 || !Pos->getOperand(0).getReg().isVirtual() ||
        !Pos->getOperand(1).getReg().isVirtual())
      return false;
  }
  for (auto Tail = std::next(Branch); Tail != MBB.end(); ++Tail)
    if (!Tail->isDebugInstr() && Tail->getOpcode() != V6Clang::JMP)
      return false;
  if (std::distance(MBB.begin(), Pos) < 2 ||
      llvm::any_of(MBB.successors(), [](const MachineBasicBlock *Succ) {
        return Succ->isLiveIn(V6Clang::FLAGS);
      }))
    return false;
  auto Mask = std::prev(Pos);
  auto Double = std::prev(Mask);
  if (Mask->getOpcode() != V6Clang::ANI || Mask->isBundled() ||
      Mask->getPreInstrSymbol() || Mask->getPostInstrSymbol() ||
      Mask->getOperand(2).getTargetFlags() || Mask->getOperand(2).getImm() != 127 ||
      !Mask->getOperand(0).getReg().isVirtual() ||
      !MRI.use_nodbg_empty(Mask->getOperand(0).getReg()) ||
      Double->getOpcode() != V6Clang::ADDr ||
      !Double->registerDefIsDead(V6Clang::FLAGS) ||
      Double->getOperand(1).getReg() != Double->getOperand(2).getReg() ||
      Mask->getOperand(1).getReg() != Double->getOperand(2).getReg() ||
      !Double->getOperand(2).getReg().isVirtual() || Double->getOperand(2).getSubReg() ||
      Double->getOperand(1).getSubReg() || Mask->getOperand(1).getSubReg())
    return false;
  Double->clearRegisterDeads(V6Clang::FLAGS);
  MRI.markUsesInDebugValueAsUndef(Mask->getOperand(0).getReg());
  Mask->eraseFromParent();
  return true;
}

// A byte counter can claim half of HL before the allocator considers the
// pointer hint. Reserve HL for a single ADD M / MOV M,A page stream.
static bool planPageUpdate(MachineBasicBlock &MBB, MachineRegisterInfo &MRI) {
  if (!MRI.isSSA() || !MBB.isSuccessor(&MBB))
    return false;
  Register Cursor;
  for (MachineInstr &MI : MBB) {
    if (MI.getOpcode() == V6Clang::V6CLANG_CMP_M_P)
      return false;
    if (MI.getOpcode() != V6Clang::V6CLANG_ADD_M_P)
      continue;
    if (Cursor)
      return false;
    Cursor = MI.getOperand(2).getReg();
    if (!Cursor.isVirtual() || MI.getOperand(2).getSubReg())
      return false;
    auto Store = std::next(MI.getIterator());
    if (Store == MBB.instr_end() || Store->getOpcode() != V6Clang::V6CLANG_STORE8_P ||
        Store->getOperand(0).getReg() != MI.getOperand(0).getReg() ||
        Store->getOperand(1).getReg() != Cursor)
      return false;
  }
  if (!Cursor || MRI.getRegClass(Cursor) != &V6Clang::GR16RegClass)
    return false;
  auto *Phi = MRI.getVRegDef(Cursor);
  if (!Phi || !Phi->isPHI() || Phi->getParent() != &MBB)
    return false;
  for (unsigned I = 1; I < Phi->getNumOperands(); I += 2) {
    Register Next = Phi->getOperand(I).getReg();
    if (Phi->getOperand(I + 1).getMBB() != &MBB || !Next.isVirtual())
      continue;
    auto *Step = MRI.getVRegDef(Next);
    return Step && Step->getOpcode() == V6Clang::V6CLANG_INC_PAGE &&
           Step->getOperand(1).getReg() == Cursor &&
           MRI.constrainRegClass(Cursor, &V6Clang::GR16PtrRegClass);
  }
  return false;
}

// Carry a zero-extended byte IV in BC/DE. LHLD, DAD and SHLD then leave
// the exclusive bound in A undisturbed for the entire loop.
static bool planWordSum(MachineBasicBlock &BB, MachineRegisterInfo &MRI,
                        const TargetInstrInfo &TII) {
  if (!MRI.isSSA() || !BB.isSuccessor(&BB) || BB.pred_size() != 2 ||
      BB.succ_size() != 2 || BB.getParent()->getFunction().hasOptNone())
    return false;
  SmallVector<MachineInstr *, 7> Body;
  for (auto &MI : BB) {
    if (MI.isTerminator())
      break;
    if (!MI.isDebugInstr())
      Body.push_back(&MI);
  }
  auto Br = BB.getFirstTerminator();
  if (Body.size() != 7 || Br == BB.end() ||
      Br->getOpcode() != V6Clang::V6CLANG_BRCOND ||
      llvm::any_of(BB.successors(),
                   [](MachineBasicBlock *Succ) {
                     return Succ->isLiveIn(V6Clang::FLAGS);
                   }) ||
      Br->getOperand(1).getImm() != (Br->getOperand(0).getMBB() == &BB
                                         ? V6ClangCC::COND_NZ
                                         : V6ClangCC::COND_Z))
    return false;
  for (auto I = std::next(Br); I != BB.end(); ++I)
    if (!I->isDebugInstr() && I->getOpcode() != V6Clang::JMP)
      return false;
  auto *Phi = Body[0], *Pair = Body[1], *Load = Body[2], *Add = Body[3],
       *Store = Body[4], *Inc = Body[5], *Cmp = Body[6];
  if (Pair->getOpcode() == V6Clang::V6CLANG_LOAD16_G)
    std::swap(Pair, Load);
  if (!Phi->isPHI() || Phi->getNumOperands() != 5 ||
      Pair->getOpcode() != V6Clang::V6CLANG_BUILD_PAIR ||
      Load->getOpcode() != V6Clang::V6CLANG_LOAD16_G ||
      Add->getOpcode() != V6Clang::V6CLANG_ADD16 ||
      !Add->registerDefIsDead(V6Clang::A) ||
      Store->getOpcode() != V6Clang::V6CLANG_STORE16_G ||
      !Load->getOperand(1).isIdenticalTo(Store->getOperand(1)) ||
      Inc->getOpcode() != V6Clang::INRr || Cmp->getOpcode() != V6Clang::CPI ||
      !Cmp->getOperand(1).isImm() || Cmp->getOperand(1).getTargetFlags())
    return false;
  unsigned Entry = Phi->getOperand(2).getMBB() == &BB ? 3 : 1;
  auto *Pre = Phi->getOperand(Entry + 1).getMBB();
  auto Imm = [&](const MachineOperand &Op) -> int {
    auto *Def = Op.getReg().isVirtual() ? MRI.getVRegDef(Op.getReg()) : nullptr;
    if (!Def || Def->getOpcode() != V6Clang::MVIr || Op.getSubReg() ||
        !Def->getOperand(1).isImm() || Def->getOperand(1).getTargetFlags())
      return -1;
    return uint8_t(Def->getOperand(1).getImm());
  };
  int Start = Imm(Phi->getOperand(Entry));
  unsigned Limit = uint8_t(Cmp->getOperand(1).getImm());
  Register IV = Phi->getOperand(0).getReg(), Next = Inc->getOperand(0).getReg();
  Register Word = Pair->getOperand(0).getReg(),
           Value = Load->getOperand(0).getReg();
  Register Sum = Add->getOperand(0).getReg();
  if (Pre->succ_size() != 1 || Start < 0 || unsigned(Start) >= Limit ||
      Imm(Pair->getOperand(2)) != 0 || Pair->getOperand(1).getReg() != IV ||
      Inc->getOperand(1).getReg() != IV ||
      Cmp->getOperand(0).getReg() != Next ||
      Phi->getOperand(4 - Entry).getReg() != Next ||
      std::distance(MRI.use_begin(IV), MRI.use_end()) != 2 ||
      std::distance(MRI.use_begin(Next), MRI.use_end()) != 2 ||
      !MRI.hasOneUse(Word) || !MRI.hasOneUse(Value) || !MRI.hasOneUse(Sum) ||
      !Add->readsRegister(Word) || !Add->readsRegister(Value) ||
      Store->getOperand(0).getReg() != Sum)
    return false;
  auto DL = Phi->getDebugLoc();
  auto Init = MRI.createVirtualRegister(&V6Clang::GR16IdxRegClass);
  auto Bound = MRI.createVirtualRegister(&V6Clang::AccRegClass);
  auto Step = MRI.createVirtualRegister(&V6Clang::GR16IdxRegClass);
  auto Low = MRI.createVirtualRegister(&V6Clang::GR8RegClass);
  MRI.setRegClass(Word, &V6Clang::GR16IdxRegClass);
  MRI.setRegClass(Value, &V6Clang::GR16PtrRegClass);
  MRI.setRegClass(Sum, &V6Clang::GR16PtrRegClass);
  BuildMI(*Pre, Pre->getFirstTerminator(), DL, TII.get(V6Clang::LXI), Init)
      .addImm(Start);
  BuildMI(*Pre, Pre->getFirstTerminator(), DL, TII.get(V6Clang::MVIr), Bound)
      .addImm(Limit);
  BuildMI(BB, *Phi, DL, TII.get(TargetOpcode::PHI), Word)
      .addReg(Init)
      .addMBB(Pre)
      .addReg(Step)
      .addMBB(&BB);
  BuildMI(BB, *Add, Add->getDebugLoc(), TII.get(V6Clang::V6CLANG_DAD), Sum)
      .addReg(Value)
      .addReg(Word);
  BuildMI(BB, *Inc, Inc->getDebugLoc(), TII.get(V6Clang::INX), Step)
      .addReg(Word);
  BuildMI(BB, *Cmp, Cmp->getDebugLoc(), TII.get(TargetOpcode::COPY), Low)
      .addReg(Step, 0, V6Clang::sub_lo);
  BuildMI(BB, *Cmp, Cmp->getDebugLoc(), TII.get(V6Clang::CMPr))
      .addReg(Bound)
      .addReg(Low);
  for (auto *MI : {Phi, Pair, Add, Inc, Cmp})
    MI->eraseFromParent();
  return true;
}

bool V6ClangAccumulatorPlanning::runOnMachineFunction(MachineFunction &MF) {
  if (DisableAccPlanning)
    return false;

  bool Changed = false;
  const auto &TII = *MF.getSubtarget().getInstrInfo();
  for (MachineBasicBlock &MBB : MF) {
    Changed |= planWordSum(MBB, MF.getRegInfo(), TII);
    Changed |= streamRecordStores(MBB, TII);
    Changed |= advanceWordUpdates(MBB, TII);
    Changed |= reuseDoubleZero(MBB, MF.getRegInfo());
    Changed |= planPageReduction(MBB, MF.getRegInfo(), TII);
    Changed |= planPageUpdate(MBB, MF.getRegInfo());
    Changed |= planWordTraversal(MBB, MF.getRegInfo());
    // A sentinel byte dies in the zero test. Keeping it in A avoids
    // saving a live-through accumulator on each trip around the scan.
    auto &MRI = MF.getRegInfo();
    for (MachineInstr &MI : MBB) {
      if (MI.getOpcode() == V6Clang::V6CLANG_CMP_M_P) {
        Register Ptr = MI.getOperand(1).getReg();
        if (Ptr.isVirtual() && MRI.isSSA() && MRI.getVRegDef(Ptr) &&
            MRI.getVRegDef(Ptr)->isPHI() &&
            MRI.getVRegDef(Ptr)->getParent() == &MBB &&
            MRI.constrainRegClass(Ptr, &V6Clang::GR16PtrRegClass))
          Changed = true;
      }
      // LDAX needs A. Do not allocate the saved byte of an exchange to
      // the same accumulator the second load is about to overwrite.
      if (MI.getOpcode() == V6Clang::V6CLANG_LOAD8_P && MBB.isSuccessor(&MBB)) {
        auto Next = std::next(MI.getIterator());
        Register Saved = MI.getOperand(0).getReg();
        if (Next != MBB.instr_end() && Next->getOpcode() == V6Clang::V6CLANG_LOAD8_P &&
            Saved.isVirtual() && MRI.hasOneNonDBGUse(Saved) &&
            MRI.use_instr_nodbg_begin(Saved)->getOpcode() == V6Clang::V6CLANG_STORE8_P &&
            MRI.constrainRegClass(Saved, &V6Clang::GR8NoARegClass))
          Changed = true;
      }
      if (MI.getOpcode() != V6Clang::V6CLANG_CMP8_ZERO ||
          !MBB.isSuccessor(&MBB) || !MRI.isSSA())
        continue;
      Register R = MI.getOperand(0).getReg();
      if (!R.isVirtual() || !MRI.hasOneNonDBGUse(R) ||
          MI.getOperand(0).getSubReg())
        continue;
      auto *Load = MRI.getVRegDef(R);
      if (Load && Load->getOpcode() == V6Clang::V6CLANG_LOAD8_P &&
          Load->getParent() == &MBB && std::next(Load->getIterator()) == MI.getIterator() &&
          MRI.constrainRegClass(R, &V6Clang::AccRegClass))
        Changed = true;
    }
    auto Br = MBB.getFirstTerminator();
    if (Br != MBB.end() && foldDistanceBranch(MBB, *Br, TII)) {
      Changed = true;
      continue;
    }
    if (Br == MBB.end() || Br->getOpcode() != V6Clang::V6CLANG_BRCOND ||
        std::distance(MBB.begin(), Br) < 3 ||
        llvm::any_of(MBB.successors(), [](MachineBasicBlock *Succ) {
          return Succ->isLiveIn(V6Clang::FLAGS);
        }))
      continue;
    int64_t CC = Br->getOperand(1).getImm();
    if (CC != V6ClangCC::COND_P && CC != V6ClangCC::COND_M)
      continue;

    // ADD A,A; STA addr; test sign(old A). STA preserves the
    // carry from doubling, so the input need not survive the write.
    auto Test = std::prev(Br);
    auto Store = std::prev(Test);
    auto Add = std::prev(Store);
    if (Test->getOpcode() != V6Clang::V6CLANG_CMP8_ZERO ||
        Store->getOpcode() != V6Clang::STA ||
        Add->getOpcode() != V6Clang::ADDr ||
        !Add->getOperand(1).getReg().isVirtual() ||
        Add->getOperand(1).getReg() != Add->getOperand(2).getReg() ||
        Add->getOperand(1).getSubReg() ||
        Add->getOperand(0).getReg() != Store->getOperand(0).getReg() ||
        !Add->getOperand(0).getReg().isVirtual() ||
        !MF.getRegInfo().hasOneNonDBGUse(Add->getOperand(0).getReg()) ||
        Test->getOperand(0).getReg() != Add->getOperand(2).getReg() ||
        Test->getOperand(0).getSubReg() || Add->getOperand(2).getSubReg())
      continue;
    Br->getOperand(1).setImm(CC == V6ClangCC::COND_P ? V6ClangCC::COND_NC
                                                     : V6ClangCC::COND_C);
    Add->clearRegisterDeads(V6Clang::FLAGS);
    Test->eraseFromParent();
    Changed = true;
  }
  return Changed;
}

FunctionPass *llvm::createV6ClangAccumulatorPlanningPass() {
  return new V6ClangAccumulatorPlanning();
}
