param([string]$EmulatorSource = "$PSScriptRoot/../tools/v6emul/libs/v6core/src/cpu_i8080.cpp")

$ErrorActionPreference = 'Stop'
$target = "$PSScriptRoot/../llvm/lib/Target/V6Clang"
$rows = @(Get-Content $EmulatorSource | Where-Object { $_ -match '^\s*\d,.*// [0-9A-F]\s*$' })
if ($rows.Count -ne 16) { throw "Expected 16 emulator timing rows, found $($rows.Count)" }
$ticks = foreach ($index in 0..15) {
    $values, $label = $rows[$index] -split '//'
    $row = $values.Trim().TrimEnd(',').Split(',')
    if ($row.Count -ne 16 -or $label.Trim() -ne $index.ToString('X')) { throw "Invalid timing row $index" }
    foreach ($value in $row) { 4 * [int]$value }
}
if ($ticks.Count -ne 256) { throw "Expected 256 emulator entries, found $($ticks.Count)" }

$schedule = Get-Content -Raw "$target/V6ClangSchedule.td"
$latency = @{}
foreach ($entry in [regex]::Matches($schedule, 'WriteRes<(\w+),\s*\[\]>\s*\{\s*let Latency = (\d+)')) {
    $latency.Add($entry.Groups[1].Value, 4 * [int]$entry.Groups[2].Value)
}
$cycles = @{}
foreach ($entry in [regex]::Matches($schedule, 'InstRW<\[(\w+)\],\s*\(instrs ([^)]+)\)')) {
    foreach ($name in $entry.Groups[2].Value -split ',\s*') {
        $cycles.Add($name, $latency[$entry.Groups[1].Value])
    }
}
$definitions = Select-String -Path "$target/V6ClangInstrInfo.td" -Pattern '^\s*def (\w+)\s*:\s*V6ClangInst' |
    ForEach-Object { $_.Matches[0].Groups[1].Value }
if (Compare-Object $definitions @($cycles.Keys) -CaseSensitive) { throw 'Schedule and instruction definitions differ' }

$opcodes = @(
    'NOP LXI STAX INX INRr DCRr MVIr RLC NOP DAD LDAX DCX INRr DCRr MVIr RRC'
    'NOP LXI STAX INX INRr DCRr MVIr RAL NOP DAD LDAX DCX INRr DCRr MVIr RAR'
    'NOP LXI SHLD INX INRr DCRr MVIr DAA NOP DAD LHLD DCX INRr DCRr MVIr CMA'
    'NOP LXI STA INX INRM DCRM MVIM STC NOP DAD LDA DCX INRr DCRr MVIr CMC'
) -split ' '
foreach ($opcode in 0x40..0x7F) {
    $opcodes += if ($opcode -eq 0x76) { 'HLT' } elseif (($opcode -band 0x38) -eq 0x30) { 'MOVMr' }
                elseif (($opcode -band 7) -eq 6) { 'MOVrM' } else { 'MOVrr' }
}
foreach ($alu in 'ADD','ADC','SUB','SBB','ANA','XRA','ORA','CMP') {
    foreach ($reg in 0..7) { $opcodes += if ($reg -eq 6) { "${alu}M" } else { "${alu}r" } }
}
$opcodes += @(
    'RNZ POP JNZ JMP CNZ PUSH ADI RST0 RZ RET JZ JMP CZ CALL ACI RST1'
    'RNC POP JNC OUT CNC PUSH SUI RST2 RC RET JC IN CC CALL SBI RST3'
    'RPO POP JPO XTHL CPO PUSH ANI RST4 RPE PCHL JPE XCHG CPE CALL XRI RST5'
    'RP POP JP DI CP PUSH ORI RST6 RM SPHL JM EI CM CALL CPI RST7'
) -split ' '
if ($opcodes.Count -ne 256 -or $cycles.V6CLANG_TAILJMP -ne $cycles.JMP) { throw 'Invalid opcode mapping' }
foreach ($opcode in 0..255) {
    $name = $opcodes[$opcode]
    if ($cycles[$name] -eq $ticks[$opcode]) { continue }
    $message = '0x{0:X2} {1}: schedule {2}, emulator {3}' -f $opcode, $name, $cycles[$name], $ticks[$opcode]
    throw $message
}

$families = @{ MVI = 'MVIr'; INR = 'INRr DCRr'; INX = 'INX DCX'; Jcc = 'JMP JNZ JZ JNC JC JPO JPE JP JM';
    ALUreg = 'ADDr ADCr SUBr SBBr ANAr XRAr ORAr CMPr'; ALUmem = 'ADDM ADCM SUBM SBBM ANAM XRAM ORAM CMPM';
    ALUimm = 'ADI ACI SUI SBI ANI XRI ORI CPI' }
$costs = Select-String -Path "$target/V6ClangInstrCost.h" -Pattern 'constexpr V6ClangInstrCost (\w+)\{\d+,\s*(\d+)\}'
if (!$costs) { throw 'No instruction costs parsed' }
foreach ($cost in $costs) {
    $key = $cost.Matches[0].Groups[1].Value
    $names = if ($families.ContainsKey($key)) { $families[$key] -split ' ' } else { $key }
    foreach ($name in $names) {
        if ($cycles[$name] -ne [int]$cost.Matches[0].Groups[2].Value) { throw "$key disagrees with $name" }
    }
}
"Checked 256 opcode slots, $($cycles.Count) scheduled definitions and $($costs.Count) dual costs."