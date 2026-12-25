//===-- V6ClangSchedule.td - V6CLANG Scheduling Definitions --------*- tablegen -*-===//
//
// Part of the V6CLANG backend for LLVM.
//
// Scheduling model for the Intel 8080 / KR580VM80A on Vector 06c.
// See design.md §4.4 for timing details.
//
// The 8080 is strictly in-order, single-issue. We define SchedWrite
// resources to model instruction latencies from the Vector 06c timing
// table (costs in clock cycles / "ticks").
//
//===----------------------------------------------------------------------===//

def V6ClangModel : SchedMachineModel {
  let MicroOpBufferSize = 0;    // Strictly in-order
  let IssueWidth = 1;           // One instruction at a time
  let LoadLatency = 2;          // Memory access latency in cost units
  let CompleteModel = 0;        // Allow instructions without sched info
}

//===----------------------------------------------------------------------===//
// Scheduling write resources — cycle costs
//===----------------------------------------------------------------------===//

def WriteALU4   : SchedWrite;   // 4cc:  ALU reg-reg, rotate, misc
def WriteALU8   : SchedWrite;   // 8cc:  ALU mem/imm, INR/DCR reg, SPHL, PCHL, HLT
def WriteMOV8   : SchedWrite;   // 8cc:  MOV r,r; MOV r,M; MOV M,r; MVI r,d8; LDAX; STAX
def WriteINX8   : SchedWrite;   // 8cc:  INX, DCX
def WriteDAD12  : SchedWrite;   // 12cc: DAD, INR M, DCR M, POP, IN, OUT
def WriteMOV16  : SchedWrite;   // 12cc: MVI M,d8
def WriteLXI12  : SchedWrite;   // 12cc: LXI
def WritePUSH16 : SchedWrite;   // 16cc: PUSH, LDA, STA, RST
def WriteBR12   : SchedWrite;   // 12cc: JMP, conditional branch
def WriteRET12  : SchedWrite;   // 12cc: RET (unconditional)
def WriteCondRET : SchedWrite;  // 8/16cc: Rcc (false/true)
def WriteLHLD20 : SchedWrite;   // 20cc: LHLD, SHLD
def WriteCALL24 : SchedWrite;   // 24cc: CALL, XTHL

let SchedModel = V6ClangModel in {
  def : WriteRes<WriteALU4,   []> { let Latency = 1; }
  def : WriteRes<WriteALU8,   []> { let Latency = 2; }
  def : WriteRes<WriteMOV8,   []> { let Latency = 2; }
  def : WriteRes<WriteINX8,   []> { let Latency = 2; }
  def : WriteRes<WriteDAD12,  []> { let Latency = 3; }
  def : WriteRes<WriteMOV16,  []> { let Latency = 3; }
  def : WriteRes<WriteLXI12,  []> { let Latency = 3; }
  def : WriteRes<WritePUSH16, []> { let Latency = 4; }
  def : WriteRes<WriteBR12,   []> { let Latency = 3; }
  def : WriteRes<WriteRET12,  []> { let Latency = 3; }
  def : WriteRes<WriteCondRET,[]> { let Latency = 4; }
  def : WriteRes<WriteLHLD20, []> { let Latency = 5; }
  def : WriteRes<WriteCALL24, []> { let Latency = 6; }

    def : InstRW<[WriteALU4], (instrs ADDr, ADCr, SUBr, SBBr, ANAr, XRAr, ORAr,
      CMPr, RLC, RRC, RAL, RAR, XCHG, NOP, CMA, STC, CMC, DAA, EI, DI)>;
    def : InstRW<[WriteALU8], (instrs ADDM, ADCM, SUBM, SBBM, ANAM, XRAM, ORAM,
      CMPM, ADI, ACI, SUI, SBI, ANI, XRI, ORI, CPI, INRr, DCRr, SPHL, PCHL, HLT)>;
    def : InstRW<[WriteMOV8], (instrs MOVrr, MOVrM, MOVMr, MVIr, LDAX, STAX)>;
    def : InstRW<[WriteINX8], (instrs INX, DCX)>;
    def : InstRW<[WriteDAD12], (instrs DAD, INRM, DCRM, POP, IN, OUT)>;
    def : InstRW<[WriteMOV16], (instrs MVIM)>;
    def : InstRW<[WriteLXI12], (instrs LXI)>;
    def : InstRW<[WritePUSH16], (instrs PUSH, LDA, STA, RST0, RST1, RST2, RST3,
      RST4, RST5, RST6, RST7)>;
    def : InstRW<[WriteBR12], (instrs JMP, JNZ, JZ, JNC, JC, JPO, JPE, JP, JM,
      V6CLANG_TAILJMP)>;
    def : InstRW<[WriteRET12], (instrs RET)>;
    def : InstRW<[WriteCondRET], (instrs RNZ, RZ, RNC, RC, RPO, RPE, RP, RM)>;
    def : InstRW<[WriteLHLD20], (instrs LHLD, SHLD)>;
    def : InstRW<[WriteCALL24], (instrs CALL, CNZ, CZ, CNC, CC, CPO, CPE, CP, CM, XTHL)>;
}
