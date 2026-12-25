#!/usr/bin/env python3
"""Build and run all V6CLANG performance benchmarks.

Compilers tested: v6clang (this repo, baseline), c8080, z88dk/sccz80,
and x80cc on its comparison kernels.

The original programs write a checksum byte to port 0xED before halting.
The x80cc kernels instead return a 16-bit checksum in HL. Both groups
are timed by v6emul.

Environment variables:
    V6EMUL  (required) Path to the v6emul executable. Runs every ROM to
            collect cycle counts and checksums; without it the whole
            benchmark run fails.
    C8080   (optional) Path to the c8080 reference compiler executable.
            Enables the c8080 comparator column; skipped if unset.
    Z88DK   (optional) Root of the z88dk installation (containing
            bin/zcc.exe and lib/config). Enables the z88dk/sccz80
            comparator column; skipped if unset.
    V6ASM   (required) Reference assembler for the runtime benchmarks.
    X80CC_BENCH (optional) Directory containing a replacement kernels.c.
    X80CC   (optional) Path to x80cc.exe. Defaults to a local release
            under tests/benchmarks/build/x80cc.

The v6clang baseline uses this repo's own clang (llvm-build/bin/clang.exe)
and needs no environment variable.

Run:    python tests/benchmarks/run_benchmarks.py
Output: tests/benchmarks/results.md (+ stdout summary)
"""
from __future__ import annotations

import argparse
import heapq
import os
import random
import re
import struct
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path
from statistics import geometric_mean
from tempfile import TemporaryDirectory

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
SRC = HERE / "src"
BUILD = HERE / "build"
ASM = BUILD / "listings"
REPORT = HERE / "results.md"

V6CLANG_CLANG = REPO / "llvm-build" / "bin" / "clang.exe"
C8080 = os.environ.get("C8080")
V6EMUL = os.environ.get("V6EMUL")
V6ASM = os.environ.get("V6ASM")
Z88DK = Path(os.environ["Z88DK"]) if os.environ.get("Z88DK") else None
ZCC = Z88DK / "bin" / "zcc.exe" if Z88DK else None
ZCC_BIN = ZCC.parent if ZCC else None
ZCC_CFG = Z88DK / "lib" / "config" if Z88DK else None
X80_BUILD = BUILD / "x80cc"

PROGRAMS = ["bsort", "sieve", "fib_crc", "fannkuch", "lfsr16"]
EXPECTED = {"bsort": 0x98, "sieve": 0xEC, "fib_crc": 0x2B, "fannkuch": 0x10,
            "lfsr16": 0x1D}
KERNEL_CHECKSUMS = {
    "k_none": 0x0000, "k_sum": 0x4E84, "k_fill": 0x7F80, "k_bytes": 0x005A,
    "k_crc": 0x0000, "k_sort": 0x06A0, "k_sieve": 0x00AC,
    "k_muldiv": 0xE5E1, "k_struct": 0xFF90, "k_calls": 0x27B6,
    "k_memset": 0x0855, "k_columns": 0x1E00, "k_bits": 0xCD14,
    "k_strings": 0xFF4E, "k_structs": 0xE82A, "k_longs": 0x6353, "k_pressure": 0x20C7,
    "k_page_lookup": 0x61E0, "k_plane_write": 0x5F80, "k_copy_dynamic": 0x7F87,
    "k_delta8": 0x009B, "k_carry_mask": 0x205B, "k_bitreader": 0x159E,
    "k_state_dispatch": 0x0766,
    "k_page_word_lookup": 0xFB00, "k_page_word_store": 0xE780,
    "k_page_records": 0x8EF8, "k_page_tiles": 0x6E00,
    "k_lut_byte": 0xFAC5, "k_lut_word": 0xDF80,
    "k_lut_shared": 0xF6D0, "k_lut_mixed": 0xF900,
}
# Environment variable each optional comparator depends on, and how to set it.
COMPILER_ENV = {
    "c8080": (
        "C8080",
        "path to the c8080 executable",
        r"$env:C8080 = 'C:\path\to\c8080.exe'",
    ),
    "z88dk": (
        "Z88DK",
        "root of the z88dk installation (containing bin\\zcc.exe and lib\\config)",
        r"$env:Z88DK = 'C:\path\to\z88dk'",
    ),
}
# Generous safety cap: long enough for fannkuch-style N=9 runs (~50-100M cc
# expected per the z88dk reference) without bailing too early. A real
# emulator stall would still terminate the run via exit code; this just
# bounds runaway loops in broken codegen.
MAX_CYCLES = 1_000_000_000


@dataclass
class Result:
    compiler: str
    program: str
    rom_size: int
    cycles: int | None
    checksum: int | None
    flags: str
    error: str | None = None
    skipped: bool = False

    @property
    def ok(self) -> bool:
        return (
            not self.skipped
            and
            self.error is None
            and self.checksum == EXPECTED[self.program]
            and self.cycles is not None
        )


# ---------------------------------------------------------------------------

def emulator_command(rom: Path, load_addr: int) -> list[str]:
    return [
        str(V6EMUL),
        "--rom", str(rom),
        "--load-addr", f"0x{load_addr:04X}",
        "--halt-exit",
        "--dump-cpu",
        "-run-cycles", str(MAX_CYCLES),
    ]


def run_emul(rom: Path, load_addr: int) -> tuple[int | None, int | None]:
    """Return (cycles, checksum) parsed from v6emul output."""
    out = subprocess.run(emulator_command(rom, load_addr),
                         capture_output=True, text=True).stdout
    cyc = re.search(r"after (\d+) cpu_cycles", out)
    val = re.search(r"value=0x([0-9A-Fa-f]+)", out)
    if not (cyc and "HALT" in out):
        return None, None
    return int(cyc.group(1)), (int(val.group(1), 16) if val else None)


def make_z88dk_env() -> dict[str, str]:
    env = os.environ.copy()
    env["ZCCCFG"] = str(ZCC_CFG)
    env["PATH"] = f"{ZCC_BIN};{env['PATH']}"
    return env


def probe_z88dk() -> str | None:
    if Z88DK is None:
        return "Z88DK is not configured; set it to the z88dk installation root"
    if not ZCC.exists():
        return f"{ZCC.name} not found"
    if not ZCC_CFG.is_dir():
        return "z88dk config directory not found"
    try:
        subprocess.run([str(ZCC)], capture_output=True, text=True,
                       env=make_z88dk_env())
    except OSError as exc:
        return f"unable to launch {ZCC.name}: {exc}"
    return None


def probe_c8080() -> str | None:
    if not C8080:
        return "C8080 is not configured; set it to the c8080 executable"
    if not Path(C8080).is_file():
        return f"{Path(C8080).name} not found"
    try:
        subprocess.run([str(C8080)], capture_output=True, text=True,
                       stdin=subprocess.DEVNULL, timeout=30)
    except (OSError, subprocess.TimeoutExpired) as exc:
        return f"unable to launch {Path(C8080).name}: {exc}"
    return None


def skipped_result(compiler: str, prog: str, flags: str, reason: str) -> Result:
    return Result(compiler, prog, 0, None, None, flags,
                  error=reason, skipped=True)


# ---------------------------------------------------------------------------

def build_v6clang(prog: str, opt: str) -> Result:
    rom = BUILD / f"v6clang_{prog}_{opt}.rom"
    rom.unlink(missing_ok=True)
    cmd = [str(V6CLANG_CLANG), "-target", "i8080-unknown-v6clang",
           f"-{opt}",
           str(SRC / f"{prog}.c"), "-o", str(rom)]
    p = subprocess.run(cmd, capture_output=True, text=True)
    if p.returncode != 0 or not rom.exists():
        return Result("v6clang", prog, 0, None, None, opt,
                      error=p.stderr.strip()[:200] or "build failed")
    # Also emit .asm next to the source for analysis.
    asm = ASM / f"v6clang_{prog}_{opt}.s"
    subprocess.run(
        [str(V6CLANG_CLANG), "-target", "i8080-unknown-v6clang",
         f"-{opt}",
         "-S", "-mllvm", "-mv6clang-annotate-pseudos",
         str(SRC / f"{prog}.c"), "-o", str(asm)],
        capture_output=True, text=True,
    )
    cyc, chk = run_emul(rom, 0x0100)
    return Result("v6clang", prog, rom.stat().st_size, cyc, chk, opt)


def build_c8080(prog: str) -> Result:
    com = BUILD / f"c8080_{prog}.com"
    asm = ASM / f"c8080_{prog}.asm"
    com.unlink(missing_ok=True); asm.unlink(missing_ok=True)
    cmd = [str(C8080), "-Ocpm", f"-I{SRC}",
           str(SRC / f"{prog}.c"),
           "-o", str(com), "-a", str(asm)]
    p = subprocess.run(cmd, capture_output=True, text=True)
    if p.returncode != 0 or not com.exists():
        return Result("c8080", prog, 0, None, None, "-Ocpm",
                      error=(p.stdout + p.stderr).strip()[:200])
    cyc, chk = run_emul(com, 0x0100)
    return Result("c8080", prog, com.stat().st_size, cyc, chk, "-Ocpm")


def build_z88dk(prog: str) -> Result:
    out = BUILD / f"z88dk_{prog}"
    com = Path(str(out) + ".COM")
    bin_path = BUILD / f"z88dk_{prog}.bin"
    for f in (out, com, bin_path):
        f.unlink(missing_ok=True)
    env = make_z88dk_env()
    flags = ["+cpm", "-clib=8080", "-m8080", "-compiler=sccz80",
             "-SO3", "-O3", "-create-app",
             "-pragma-define:CRT_INITIALIZE_BSS=0",
             "-pragma-define:CRT_ENABLE_STDIO=0",
             "-pragma-output:noprotectmsdos",
             f"-I{SRC}"]
    cmd = [str(ZCC), *flags, str(SRC / f"{prog}.c"), "-o", str(out)]
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, env=env)
    except OSError as exc:
        return skipped_result("z88dk", prog, " ".join(flags[:8]),
                              f"unable to launch {ZCC.name}: {exc}")
    if not com.exists():
        return Result("z88dk", prog, 0, None, None, " ".join(flags[:8]),
                      error=(p.stdout + p.stderr).strip()[:200])
    # Also emit .asm via -S (no-link compile) for analysis.
    asm_out = ASM / f"z88dk_{prog}.asm"
    s_tmp = BUILD / f"z88dk_{prog}_s"
    s_tmp.unlink(missing_ok=True)
    try:
        subprocess.run(
            [str(ZCC), *flags, "-S", str(SRC / f"{prog}.c"), "-o", str(s_tmp)],
            capture_output=True, text=True, env=env,
        )
    except OSError:
        pass
    if s_tmp.exists():
        asm_out.write_bytes(s_tmp.read_bytes())
    # Wrap .COM into a flat ROM with BDOS stub: org 0 jumps to 0x0100,
    # 0x0005 is RET so any BDOS call returns harmlessly.
    com_bytes = com.read_bytes()
    img = bytearray(0x100 + len(com_bytes))
    img[0:3] = b"\xC3\x00\x01"          # JMP 0x0100
    img[5] = 0xC9                        # RET at BDOS entry
    for i in range(6, 16):
        img[i] = 0xC9
    img[0x100:0x100 + len(com_bytes)] = com_bytes
    bin_path.write_bytes(bytes(img))
    cyc, chk = run_emul(bin_path, 0x0000)
    return Result("z88dk", prog, len(com_bytes), cyc, chk,
                  "+cpm -clib=8080 -m8080 sccz80 -SO3 -O3")


# ---------------------------------------------------------------------------

def fmt_row(r: Result, baseline_cycles: int | None, md: bool = False) -> str:
    if r.skipped:
        return f"SKIPPED ({r.error or 'unavailable'})"
    if not r.ok:
        return f"FAIL ({r.error or 'wrong checksum'})"
    sz = r.rom_size
    cc = r.cycles
    if md:
        if baseline_cycles and cc:
            ratio = cc / baseline_cycles
            return (f"**{sz} B** / <span style=\"color:gray\">{cc:,} cc</span> "
                    f"(**{ratio:.2f}x**)")
        return f"**{sz} B** / <span style=\"color:gray\">{cc:,} cc</span>"
    if baseline_cycles and cc:
        ratio = cc / baseline_cycles
        return f"{sz} B / {cc:,} cc ({ratio:.2f}x)"
    return f"{sz} B / {cc:,} cc"


def run_checked(cmd: list[str]) -> str:
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=180)
    if p.returncode:
        raise RuntimeError(f"{cmd[0]} exited with {p.returncode}: "
                           f"{(p.stdout + p.stderr).strip()}")
    return p.stdout + p.stderr


def run_runtime_benchmarks(verbose: bool) -> tuple[list[str], bool]:
    lines = ["## Assembly runtime benchmarks", "",
             "| Benchmark | Cycles | Description |",
             "|---|---:|---|"]
    fixtures = sorted((HERE / "runtime").glob("bench_*.asm"))
    if not fixtures:
        raise RuntimeError("no assembly benchmark fixtures found")
    failed = False
    with TemporaryDirectory(dir=BUILD) as directory:
        image = Path(directory) / "runtime.bin"
        for source in fixtures:
            name, desc = source.stem, ""
            try:
                # Read only the metadata comments preceding the assembly.
                header = re.match(r"(?:[ \t]*;[^\n]*\n|\s*\n)*",
                                  source.read_text(encoding="utf-8"))[0]
                fields = dict(re.findall(r"^;\s*(TEST|DESC|EXPECT_OUTPUT):[ \t]*(.+)$",
                                         header, re.MULTILINE))
                name = fields.get("TEST", name)
                desc = fields.get("DESC", "")
                expected = [int(value) for value in fields["EXPECT_OUTPUT"].split(",")]
                image.unlink(missing_ok=True)
                run_checked([str(V6ASM), str(source), "-o", str(image)])
                out = run_checked(emulator_command(image, 0))
                if verbose:
                    print(out)
                halt = re.search(r"HALT at PC=0x[0-9A-Fa-f]+ after (\d+) cpu_cycles", out)
                actual = [int(value, 16) for value in
                          re.findall(r"TEST_OUT port=0xED value=0x([0-9A-Fa-f]+)", out)]
                if not halt or actual != expected:
                    raise RuntimeError(f"expected HALT and outputs {expected}, got {actual}")
                timing = f"{int(halt[1]):,}"
            except (OSError, KeyError, ValueError, RuntimeError, subprocess.TimeoutExpired) as exc:
                print(f"  {name}: FAIL: {exc}", file=sys.stderr)
                failed, timing = True, "FAIL"
            row = f"| {name} | {timing} | {desc} |"
            lines.append(row)
            print(row)
    return lines + [""], failed


RAMDISK_WINDOW = 0xA000
RAMDISK_BLOCK = 0x4000


def verify_ramdisk(out: str, blocks: list[bytes]) -> None:
    _, marker, dump = out.partition("RAMDISK 0:\n")
    if not marker:
        raise RuntimeError("v6emul did not dump RAM-disk 0")
    rows = dict(re.findall(r"^([0-9A-Fa-f]{6}):((?: [0-9A-Fa-f]{2}){16})$", dump, re.MULTILINE))
    for bank, expected in enumerate(blocks):
        start = bank * 0x10000 + RAMDISK_WINDOW
        try:
            actual = bytes.fromhex("".join(rows[f"{addr:06X}"]
                                           for addr in range(start, start + RAMDISK_BLOCK, 16)))
        except KeyError as exc:
            raise RuntimeError(f"incomplete RAM-disk dump at {exc}") from exc
        if actual != expected:
            offset = next(i for i, (a, b) in enumerate(zip(actual, expected)) if a != b)
            raise RuntimeError(f"RAM-disk bank {bank} mismatch at 0x{RAMDISK_WINDOW + offset:04X}: "
                               f"got 0x{actual[offset]:02X}, expected 0x{expected[offset]:02X}")


def memory_dump(out: str) -> bytes:
    _, marker, dump = out.partition("MEMORY:\n")
    rows = re.findall(r"^([0-9A-F]{4}):((?: [0-9A-F]{2}){16})$", dump, re.MULTILINE)
    if not marker or [int(addr, 16) for addr, _ in rows] != list(range(0, 0x10000, 16)):
        raise RuntimeError("incomplete or unordered emulator memory dump")
    return bytes.fromhex("".join(row for _, row in rows))


def verify_jpeg_screen(out: str, screenshot: Path, expected: bytes) -> None:
    memory = memory_dump(out)
    planes = (0xe000, 0xc000, 0xa000, 0x8000)
    palette = (0, 4, 0x20, 0x24, 0x80, 0x84, 0xa0, 0xa4,
               0, 7, 0x38, 0x3f, 0xc0, 0xc7, 0xf8, 0xff)
    bmp = screenshot.read_bytes()
    if len(bmp) < 54 or bmp[:2] != b"BM":
        raise RuntimeError("expected an emulator BMP screenshot")
    offset, = struct.unpack_from("<I", bmp, 10)
    width, height, _, bpp = struct.unpack_from("<iiHH", bmp, 18)
    if (width, height, bpp) != (256, 256, 24) or offset + width * height * 3 > len(bmp):
        raise RuntimeError("unexpected JPEG screenshot dimensions or format")

    colors = bytearray()
    for y in range(112, 144):
        for x in range(104, 152):
            address = (x // 8) * 256 + 255 - y
            mask = 0x80 >> (x & 7)
            index = sum(1 << n for n, base in enumerate(planes) if memory[base + address] & mask)
            color = palette[index]
            pixel = offset + ((255 - y) * 256 + x) * 3
            if bmp[pixel:pixel + 3] != bytes((color & 0xc0, (color & 0x38) << 2, (color & 7) << 5)):
                raise RuntimeError(f"hardware palette mismatch at ({x}, {y}), index {index}")
            colors.append(index)
    if not all(any(color & (1 << n) for color in colors) for n in range(4)):
        raise RuntimeError("JPEG did not draw into all four screen planes")
    if len(expected) != len(colors):
        raise RuntimeError("invalid JPEG color reference dimensions")
    matches = sum(a == b for a, b in zip(colors, expected))
    # The reference uses FFmpeg's IDCT and conversion, which round differently.
    if matches * 100 < len(colors) * 95:
        raise RuntimeError(f"JPEG reference color match {matches}/{len(colors)} is below 95%")


def run_kernel_rom(image: Path, blocks: list[bytes] | None = None,
                   screen: bytes | None = None, expected: int | None = None,
                   upper_ram: bytes | None = None) -> tuple[int, int, int]:
    cmd = emulator_command(image, 0x0100)
    if blocks is not None:
        cmd += ["--dump-ramdisk", "0"]
    if screen is not None or upper_ram is not None:
        cmd.append("--dump-memory")
    if screen is not None:
        screenshot = image.with_suffix(".bmp")
        cmd += ["--screenshot", str(screenshot)]
    out = run_checked(cmd)
    halt = re.search(r"HALT at PC=0x([0-9A-Fa-f]+) after (\d+) cpu_cycles", out)
    high = re.search(r"\bH=([0-9A-Fa-f]{2})\b", out)
    low = re.search(r"\bL=([0-9A-Fa-f]{2})\b", out)
    if not (halt and high and low):
        raise RuntimeError(f"{image.name}: no HALT with HL within {MAX_CYCLES:,} cycles")
    checksum = int(high[1] + low[1], 16)
    if expected is not None and checksum != expected:
        raise RuntimeError(f"{image.name}: got HL=0x{checksum:04X}, expected 0x{expected:04X}")
    if blocks is not None:
        verify_ramdisk(out, blocks)
    if screen is not None:
        verify_jpeg_screen(out, screenshot, screen)
    if upper_ram is not None:
        memory = memory_dump(out)
        for addr, value in enumerate(upper_ram, 0x8000):
            if memory[addr] != value:
                raise RuntimeError(f"{image.name}: RAM mismatch at 0x{addr:04X}: "
                                   f"got 0x{memory[addr]:02X}, expected 0x{value:02X}")
    return int(halt[1], 16), int(halt[2]), checksum


def executable_size(symbols: Path, image: bytes, x80: bool) -> int:
    if x80:
        listing = symbols.with_suffix(".lst").read_text(encoding="utf-8")
        # sjasmplus prints the emitted bytes next to each source instruction.
        # Data directives and their continuation lines aren't instructions.
        mnemonics = set(("adc add and call ccf cp cpl daa dec di ei ex halt inc jp ld nop or "
                         "out in pop push ret rlca rla rrca rra rst sbc scf sub xor").split())
        data_directives = {"db", "defb", "dw", "defw", "ds", "defs", "align", "block"}
        pattern = r"^[ \t]*\d+\+?[ \t]+([0-9a-f]{4}) ((?:[0-9a-f]{2}(?: |$))+)[ \t]*(.*)$"
        code = end = 0
        is_data = False
        for addr, raw, statement in re.findall(pattern, listing, re.MULTILINE | re.IGNORECASE):
            start = int(addr, 16) - 0x0100
            emitted = bytes.fromhex(raw)
            if not 0 <= start < len(image):
                continue
            if start != end or image[start:start + len(emitted)] != emitted:
                raise RuntimeError(f"x80cc listing does not match the ROM at {addr}")
            end += len(emitted)
            statement = re.sub(r"^[\w.]+:?[ \t]+(?=(?:def[bsw]|db|ds|dw)\b)", "", statement,
                               flags=re.IGNORECASE)
            statement = re.sub(r"^[\w.]+:[ \t]*", "", statement).split(";", 1)[0].split()
            if statement:
                mnemonic = statement[0].lower()
                is_data = mnemonic in data_directives
                if not is_data and mnemonic not in mnemonics:
                    raise RuntimeError(f"unrecognized x80cc listing statement at {addr}: {mnemonic}")
            elif not is_data:
                raise RuntimeError(f"unclassified x80cc listing bytes at {addr}")
            if not is_data:
                code += len(emitted)
        if end != len(image):
            raise RuntimeError(f"x80cc listing covers {end} of {len(image)} ROM bytes")
    else:
        text = symbols.read_text(encoding="utf-8")
        sections = re.findall(r"^\s*[0-9a-f]+\s+[0-9a-f]+\s+([0-9a-f]+)\s+\d+\s+\.text\s*$",
                              text, re.MULTILINE | re.IGNORECASE)
        code = sum(int(size, 16) for size in sections)
    if not 0 < code <= len(image):
        raise RuntimeError(f"invalid executable byte count ({code}) in {symbols}")
    return code


def measure_kernel(compiler: Path, source: Path, kernel: str, expected: int, x80: bool,
                   work: Path, blocks: list[bytes] | None = None,
                   screen: bytes | None = None, video: bool = False,
                   keep_rom_as: Path | None = None,
                   upper_ram: bytes | None = None) -> tuple[int, int, int | None]:
    image = work / (f"{kernel}.bin" if x80 else f"{kernel}.rom")
    measure_code = blocks is not None or screen is not None or upper_ram is not None
    if x80:
        symbols = image.with_suffix(".sym")
        pattern = r"^_main: EQU 0x([0-9A-Fa-f]+)[ \t]*$"
        flags = ["-O3", "--target=test"]
        if video:
            flags.append("--stack-top=0x8000")
        if measure_code:
            flags.append("--lst")
    else:
        symbols = image.with_suffix(".map")
        pattern = r"^[ \t]*([0-9A-Fa-f]+)[ \t]+(?:[0-9A-Fa-f]+[ \t]+){3}main[ \t]*$"
        flags = ["-target", "i8080-unknown-v6clang", "-O2", f"-Wl,-Map={symbols}"]
        if video:
            flags.append("-Wl,--defsym=__stack_top=0x8000")
    run_checked([str(compiler), *flags, f"-DKERNEL={kernel}",
                 "-o", str(image), str(source)])
    data = image.read_bytes()
    if keep_rom_as is not None:
        keep_rom_as.write_bytes(data)
    entries = re.findall(pattern, symbols.read_text(encoding="utf-8"), re.MULTILINE)
    if blocks is not None:
        if not 32 * 1024 < len(data) < 42 * 1024:
            raise RuntimeError(f"{image.name}: {len(data):,} bytes; expected strictly between 32 and 42 KiB")
        if len(data) + 0x0100 > RAMDISK_WINDOW:
            raise RuntimeError(f"{image.name}: ROM overlaps the RAM-disk window")
    if len(entries) != 1 or not 0 <= (offset := int(entries[0], 16) - 0x0100) < len(data):
        raise RuntimeError(f"{image.name}: expected one main symbol inside the ROM")

    # Keep the CRT and BSS layout of this image, but replace main with RET.
    probe = work / "empty-main.rom"
    probe.write_bytes(data[:offset] + b"\xC9" + data[offset + 1:])
    empty_pc, empty_cycles, _ = run_kernel_rom(probe)
    pc, cycles, _ = run_kernel_rom(image, blocks, screen, expected, upper_ram)
    if pc != empty_pc or cycles < empty_cycles:
        raise RuntimeError(f"{image.name}: normal and empty-main runs disagree")
    code = executable_size(symbols, data, x80) if measure_code else None
    return len(data), cycles - empty_cycles, code


def find_x80cc() -> Path | None:
    configured = os.environ.get("X80CC")
    if configured:
        x80 = Path(configured)
        return x80 if x80.is_file() else None
    dirs = [X80_BUILD]
    if fixture_dir := os.environ.get("X80CC_BENCH"):
        dirs.insert(0, Path(fixture_dir).resolve())
    return next((exe for directory in dirs
                 for exe in sorted(directory.glob("x80cc-*/bin/x80cc.exe"), reverse=True)), None)


def run_x80_kernels(x80: Path | None) -> tuple[list[str], bool]:
    lines = ["## x80cc comparison kernels", ""]
    fixture_dir = os.environ.get("X80CC_BENCH")
    x80_source = (Path(fixture_dir).resolve() / "kernels.c" if fixture_dir
                  else SRC / "x80cc_kernels.c")
    if not x80_source.is_file():
        message = f"Missing x80cc comparison fixture: {x80_source}."
        print(message, file=sys.stderr)
        return lines + [message, ""], True

    have_x80 = x80 is not None
    configured = os.environ.get("X80CC")
    fail = bool(configured and not have_x80)
    if not have_x80:
        message = "x80cc unavailable: set `X80CC` or install it under `build/x80cc`."
        lines += [message, ""]
        print(f"\n{message}")
    else:
        try:
            version = run_checked([str(x80), "--version"]).strip()
        except (OSError, RuntimeError, subprocess.TimeoutExpired) as exc:
            message = f"Could not identify x80cc: {exc}"
            print(message, file=sys.stderr)
            return lines + [message, ""], True
        lines += [f"Local x80cc: `{version}`.", ""]

    lines += [
        "V6CLANG runs at `-O2`; x80cc uses `-O3 --target=test`.",
        "Cycles exclude each ROM's measured startup and shutdown, plus the remaining",
        "`k_none` entry overhead. Extra image bytes are measured relative to each",
        "compiler and optimization level's `k_none` image and include kernel-specific data and padding.",
        "Checksums are the expected 16-bit values in HL. Recursive `k_fib` is excluded.",
    ]
    measured = {}
    baseline_sizes = {}
    with TemporaryDirectory(dir=BUILD) as directory:
        work = Path(directory)
        # Keep every non-recursive function in the same translation unit;
        # only remove the two recursive definitions for static-stack codegen.
        original = x80_source.read_text(encoding="utf-8")
        adapted, count = re.subn(
            r"^(?:static int REC fib\(int n\)|int REC k_fib\(void\)) \{[^\n]*\}\n",
            "", original, flags=re.MULTILINE)
        if count != 2:
            message = f"Unsupported upstream fixture: expected two recursive definitions in {x80_source}."
            print(message, file=sys.stderr)
            return lines[:2] + [message, ""], True
        v6_source = work / "kernels-v6.c"
        v6_source.write_text(adapted, encoding="utf-8")
        compilers = [("V6CLANG -O2", V6CLANG_CLANG, v6_source, False)]
        if x80 is not None:
            compilers.append(("x80cc -O3", x80, x80_source, True))
        for name, compiler, source, is_x80 in compilers:
            baseline = None
            for kernel, expected in KERNEL_CHECKSUMS.items():
                try:
                    size, cycles, _ = measure_kernel(
                        compiler, source, kernel, expected, is_x80, work)
                    if kernel == "k_none":
                        baseline = cycles
                        baseline_sizes[name] = size
                        continue
                    if baseline is None or cycles < baseline:
                        raise RuntimeError("invalid or missing k_none baseline")
                    measured[name, kernel] = (size - baseline_sizes[name], cycles - baseline)
                except (OSError, RuntimeError, subprocess.TimeoutExpired) as exc:
                    print(f"  {name} {kernel}: FAIL: {exc}", file=sys.stderr)
                    fail = True
                    if kernel == "k_none":
                        break

    if baseline_sizes:
        sizes = ", ".join(f"{name}: {size} B" for name, size in baseline_sizes.items())
        lines.extend(["", f"Subtracted `k_none` image sizes: {sizes}."])
    lines.extend([
        "",
        "| Kernel | V6CLANG -O2 bytes / cycles | x80cc -O3 bytes / cycles | V6/x80 -O3 | Expected HL |",
        "|---|---:|---:|---:|---:|",
    ])
    ratios = []
    for kernel, checksum in KERNEL_CHECKSUMS.items():
        if kernel == "k_none":
            continue
        cells = []
        for name in ("V6CLANG -O2", "x80cc -O3"):
            result = measured.get((name, kernel))
            if result is None:
                cells.append("SKIPPED" if name.startswith("x80cc") and not have_x80 else "FAIL")
            else:
                size, cycles = result
                cells.append(f"{size} B / {f'{cycles:,}' if cycles else 'folded'}")
        v6 = measured.get(("V6CLANG -O2", kernel))
        ref = measured.get(("x80cc -O3", kernel))
        ratio = "-"
        if v6 and ref and v6[1] and ref[1]:
            ratios.append(v6[1] / ref[1])
            ratio = f"{ratios[-1]:.2f}x"
        row = f"| {kernel} | {' | '.join(cells)} | {ratio} | `0x{checksum:04X}` |"
        lines.append(row)
        print(row)
    if ratios:
        summary = (f"**Geometric mean V6CLANG -O2 / x80cc -O3: {geometric_mean(ratios):.3f}x** "
                   f"across {len(ratios)} kernels timed on both compilers "
                   "(excluding compile-time-folded results).")
        lines.extend(["", summary])
        print(f"\n{summary}")
    return lines + [""], fail


def pack_lz4_block(data: bytes) -> bytes:
    """Encode an LZ4 block with a greedy four-byte match finder."""
    out = bytearray()
    seen = {}
    anchor = pos = 0

    def length_bytes(length: int) -> None:
        if length >= 15:
            groups, tail = divmod(length - 15, 255)
            out.extend(b"\xff" * groups)
            out.append(tail)

    def emit_literals(end: int, match: int = 0) -> None:
        literals = end - anchor
        out.append((min(literals, 15) << 4) | min(match, 15))
        length_bytes(literals)
        out.extend(data[anchor:end])

    while pos <= len(data) - 12:
        key = data[pos:pos + 4]
        previous = seen.get(key)
        seen[key] = pos
        if previous is None:
            pos += 1
            continue
        length = 4
        while pos + length < len(data) - 5 and data[previous + length] == data[pos + length]:
            length += 1
        emit_literals(pos, length - 4)
        out.extend((pos - previous).to_bytes(2, "little"))
        length_bytes(length - 4)
        pos += length
        anchor = pos
    emit_literals(len(data))
    return bytes(out)


def lz4_fixture() -> list[bytes]:
    # Four 16 KiB banks of 8x8, 8-bit textured tiles. The tile map reuses
    # tiles in a different order rather than appending unreferenced padding.
    rng = random.Random(8080)
    banks = []
    for _ in range(4):
        tiles = [
            bytes((tile * 11 + (i // 8) * 7 + rng.getrandbits(5)) & 255 for i in range(64))
            for tile in range(136)
        ]
        tiles[:6] = [bytes([16]) * 64] * 6
        banks.append(b"".join(tiles + [tiles[(i * 13) % len(tiles)] for i in range(120)]))
    return banks


def write_payload(header, name: str, data: bytes) -> None:
    header.write(f"static const unsigned char {name}[] = {{\n")
    for pos in range(0, len(data), 24):
        header.write(",".join(str(byte) for byte in data[pos:pos + 24]) + ",\n")
    header.write("};\n")


def tile_fixture() -> tuple[bytes, bytes, bytes]:
    rng = random.Random(8080)
    cells = bytes(rng.randrange(256) for _ in range(32 * 32))
    pixels = bytes(rng.randrange(16) for _ in range(64 * 8 * 8))
    tiles = bytes(sum(((pixels[t * 64 + y * 8 + x] >> plane) & 1) << (7 - x)
                      for x in range(8))
                  for t in range(64) for plane in range(4) for y in range(8))
    # Render the reference from color indices, not the packed tile bytes.
    screen = bytearray(32768)
    for y in range(256):
        for x in range(256):
            cell = cells[(y // 8) * 32 + x // 8]
            row = 7 - y % 8 if cell & 64 else y % 8
            color = pixels[(cell & 63) * 64 + row * 8 + x % 8]
            if cell & 128:
                color ^= 15
            for plane in range(4):
                if color & (1 << plane):
                    screen[(3 - plane) * 8192 + (x // 8) * 256 + 255 - y] |= 128 >> (x % 8)
    return cells, tiles, bytes(screen)


def grid_fixture() -> tuple[bytes, bytes]:
    rng = random.Random(606)
    walls = bytearray(64 * 48)
    for y in range(48):
        for x in range(64):
            walls[y * 64 + x] = x in (0, 63) or y in (0, 47) or rng.randrange(4) == 0
    # Leave both exits from the starting cell open.
    walls[65] = walls[66] = walls[129] = 0
    # Use Dijkstra's algorithm as an independent reference for the FIFO search.
    dist = [0xffff] * len(walls)
    dist[65] = 0
    pending = [(0, 1, 1)]
    while pending:
        cost, x, y = heapq.heappop(pending)
        for nx, ny in ((x, y - 1), (x, y + 1), (x - 1, y), (x + 1, y)):
            pos = ny * 64 + nx
            if not walls[pos] and cost + 1 < dist[pos]:
                dist[pos] = cost + 1
                heapq.heappush(pending, (cost + 1, nx, ny))
    return bytes(walls), struct.pack("<3072H", *dist)


def run_complex_benchmarks(x80: Path | None) -> tuple[list[str], bool]:
    blocks = lz4_fixture()
    packed = [pack_lz4_block(block) for block in blocks]
    packed_size = sum(map(len, packed))
    jpeg = (SRC / "jpeg_scene.jpg").read_bytes()
    screen = bytes(int(c, 16) for c in (SRC / "jpeg_colors.txt").read_text(encoding="ascii")
                   if not c.isspace())
    lines = [
        "## Complex workloads", "",
        f"- **LZ4 RAM-disk unpacker:** {packed_size:,} packed bytes to 65,536 bytes "
        "across four banks, checked byte for byte.",
        f"- **Fixed-point JPEG renderer:** {len(jpeg):,} packed bytes to a centered 48×32 "
        "picture using all four screen planes. The screenshot must match the hardware "
        "palette for every pixel, and at least 95% of the indices must match the FFmpeg reference.",
        "- **Tile-map renderer:** 32×32 tiles with vertical flips and color inversion. "
        "All 32,768 bytes of the four 256×256 screen planes are checked.",
        "- **Grid pathfinder:** four-way breadth-first search on a 64×48 obstacle map. "
        "All 3,072 distances are checked against Dijkstra's algorithm.",
        "",
        "V6CLANG runs at `-O2`; x80cc uses `-O3 --target=test`.",
        "Full ROM includes input data. Executable code includes startup and linked routines, "
        "but excludes data. Cycles exclude startup, shutdown and entry overhead; "
        "JPEG cycles include display setup and raster settling.",
        "",
        "| Workload | Compiler | Full ROM | Executable code | Cycles | Output check |",
        "|---|---|---:|---:|---:|---|",
    ]
    fail = False
    with TemporaryDirectory(dir=BUILD) as directory:
        work = Path(directory)
        for name in ("lz4_unpack.c", "jpeg_unpack.c", "tile_map.c", "grid_path.c"):
            (work / name).write_bytes((SRC / name).read_bytes())
        with (work / "lz4_payload.h").open("w", encoding="ascii") as header:
            for bank, data in enumerate(packed):
                write_payload(header, f"block_{bank}", data)
            header.write("static const unsigned char *const lz4_blocks[] = "
                         "{block_0, block_1, block_2, block_3};\n")
            sizes = ", ".join(str(len(data)) for data in packed)
            header.write(f"static const unsigned lz4_sizes[] = {{{sizes}}};\n")
        with (work / "jpeg_payload.h").open("w", encoding="ascii") as header:
            write_payload(header, "jpeg_data", jpeg)
        cells, tiles, planes = tile_fixture()
        with (work / "tile_payload.h").open("w", encoding="ascii") as header:
            write_payload(header, "tile_map", cells)
            write_payload(header, "tiles", tiles)
        walls, distances = grid_fixture()
        with (work / "grid_payload.h").open("w", encoding="ascii") as header:
            write_payload(header, "walls", walls)
        for workload, stem, ramdisk, picture, upper_ram in (
                ("LZ4 RAM-disk unpacker", "lz4_unpack", blocks, None, None),
                ("Fixed-point JPEG renderer", "jpeg_unpack", None, screen, None),
                ("Tile-map renderer", "tile_map", None, None, planes),
                ("Grid pathfinder", "grid_path", None, None, distances)):
            source = work / f"{stem}.c"
            for name, compiler in (("V6CLANG", V6CLANG_CLANG), ("x80cc", x80)):
                prefix = f"| {workload} | {name} |"
                if compiler is None:
                    row = f"{prefix} - | - | - | SKIPPED (toolchain unavailable) |"
                    fail |= bool(os.environ.get("X80CC"))
                else:
                    try:
                        is_x80 = name == "x80cc"
                        video = picture is not None or upper_ram is not None
                        opt = "O3" if is_x80 else "O2"
                        rom = BUILD / f"{name.lower()}_{stem}_{opt}.rom"
                        _, baseline, _ = measure_kernel(
                            compiler, source, "k_none", 0, is_x80, work, video=video)
                        size, cycles, code = measure_kernel(
                            compiler, source, f"k_{stem}", 0, is_x80, work,
                            blocks=ramdisk, screen=picture, video=video, keep_rom_as=rom,
                            upper_ram=upper_ram)
                        if code is None or cycles <= baseline:
                            raise RuntimeError("missing code size or invalid cycle count")
                        if picture is not None:
                            (BUILD / f"jpeg-{name.lower()}.bmp").write_bytes(
                                (work / f"k_{stem}.bmp").read_bytes())
                        row = f"{prefix} {size:,} B | {code:,} B | {cycles - baseline:,} | PASS |"
                    except (OSError, RuntimeError, subprocess.TimeoutExpired) as exc:
                        print(f"  {name} {workload}: FAIL: {exc}", file=sys.stderr)
                        row = f"{prefix} - | - | - | FAIL |"
                        fail = True
                lines.append(row)
                print(row)
    return lines + [""], fail


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("-v", "--verbose", action="store_true", help="show runtime emulator output")
    args = parser.parse_args()
    ASM.mkdir(parents=True, exist_ok=True)
    # V6EMUL is required: it runs every ROM to collect cycle counts/checksums.
    # C8080 and Z88DK are optional comparators (see probe_c8080/probe_z88dk).
    if not V6EMUL or not Path(V6EMUL).is_file():
        print("ERROR: set V6EMUL to the separately installed executable", file=sys.stderr)
        return 2
    if not V6ASM or not Path(V6ASM).is_file():
        print("ERROR: set V6ASM to the separately installed executable", file=sys.stderr)
        return 2
    print("Building and running benchmark matrix...\n")

    results: dict[tuple[str, str], Result] = {}

    # v6clang baseline = -O2.  Also run -O1, -Os for context.
    for prog in PROGRAMS:
        for opt in ("O1", "O2", "Os"):
            r = build_v6clang(prog, opt)
            results[(f"v6clang-{opt}", prog)] = r
            print(f"  v6clang -{opt:3} {prog:8} -> {fmt_row(r, None)}")

    c8080_issue = probe_c8080()
    if c8080_issue is None:
        for prog in PROGRAMS:
            r = build_c8080(prog)
            results[("c8080", prog)] = r
            print(f"  c8080         {prog:8} -> {fmt_row(r, None)}")
    else:
        print(f"  c8080         skipped -> {c8080_issue}")
        for prog in PROGRAMS:
            r = skipped_result("c8080", prog, "-Ocpm", c8080_issue)
            results[("c8080", prog)] = r
            print(f"  c8080         {prog:8} -> {fmt_row(r, None)}")

    z88dk_issue = probe_z88dk()
    if z88dk_issue is None:
        for prog in PROGRAMS:
            r = build_z88dk(prog)
            results[("z88dk", prog)] = r
            print(f"  z88dk         {prog:8} -> {fmt_row(r, None)}")
    else:
        print(f"  z88dk         skipped -> {z88dk_issue}")
        for prog in PROGRAMS:
            r = skipped_result("z88dk", prog,
                               "+cpm -clib=8080 -m8080 sccz80 -SO3 -O3",
                               z88dk_issue)
            results[("z88dk", prog)] = r
            print(f"  z88dk         {prog:8} -> {fmt_row(r, None)}")

    # Validate correctness invariant.
    print("\nCorrectness invariant: all compilers must agree on checksum.")
    fail = any(not r.ok and not r.skipped for r in results.values())
    for prog in PROGRAMS:
        seen = {}
        for key, r in results.items():
            if r.program == prog and r.checksum is not None:
                seen.setdefault(r.checksum, []).append(key[0])
        if len(seen) > 1:
            print(f"  MISMATCH for {prog}: {seen}")
            fail = True
        elif seen:
            (chk,) = seen.keys()
            mark = "OK" if chk == EXPECTED[prog] else "WRONG"
            print(f"  {prog:8} checksum=0x{chk:02X} [{mark}]")
            fail = fail or (chk != EXPECTED[prog])
        else:
            print(f"  {prog:8} no checksum [FAIL]")
            fail = True

    # Build markdown table.
    baseline_key = "v6clang-O2"
    cols = [baseline_key, "v6clang-O1", "v6clang-Os", "c8080", "z88dk"]
    lines = []
    lines.append("# V6CLANG benchmark results")
    lines.append("")
    lines.append("See [setup and reproduction](README.md).")
    lines.append("")
    lines.append("## Shared C benchmarks")
    lines.append("")
    lines.append("Cycle counts and ROM sizes for pure-C benchmarks compiled "
                 "with each i8080-capable compiler and run on `v6emul`. The number "
                 "in parentheses is the cycle ratio relative to v6clang -O2.")
    lines.append("")
    lines.append("| Program | " + " | ".join(cols) + " |")
    lines.append("|---|" + "|".join(["---"] * len(cols)) + "|")
    for prog in PROGRAMS:
        baseline = results[(baseline_key, prog)]
        base_cc = baseline.cycles if baseline.ok else None
        cells = [prog]
        for c in cols:
            r = results[(c, prog)]
            cells.append(fmt_row(r, base_cc, md=True))
        lines.append("| " + " | ".join(cells) + " |")
    lines.append("")
    checksum_text = ", ".join(
        f"`{prog}`=0x{EXPECTED[prog]:02X}" for prog in PROGRAMS)
    skipped_compilers = sorted({r.compiler for r in results.values() if r.skipped})
    if skipped_compilers:
        skipped_text = ", ".join(f"`{compiler}`" for compiler in skipped_compilers)
        lines.append("All available compilers produced the same checksum byte per program "
                     f"({checksum_text}), confirming the ROMs are functionally "
                     "equivalent.")
        lines.append("")
        lines.append(f"Skipped comparator(s): {skipped_text} (toolchain unavailable during this run).")
        lines.append("")
        lines.append("### Environment setup for skipped comparators")
        lines.append("")
        lines.append("Set the following environment variable(s), then re-run the "
                     "benchmark to include the missing comparator(s):")
        lines.append("")
        for compiler in skipped_compilers:
            env = COMPILER_ENV.get(compiler)
            if env is None:
                continue
            var, desc, example = env
            lines.append(f"- **{compiler}** requires `{var}` ({desc}):")
            lines.append("")
            lines.append("  ```powershell")
            lines.append(f"  {example}")
            lines.append("  ```")
    else:
        lines.append("All compilers produced the same checksum byte per program "
                     f"({checksum_text}), confirming the ROMs are functionally "
                     "equivalent.")
    lines.append("")
    lines.append("## Compiler invocations")
    lines.append("")
    lines.append("- **v6clang**: `clang -target i8080-unknown-v6clang -O2 prog.c -o prog.rom`")
    lines.append("- **c8080**: `c8080 -Ocpm prog.c -o prog.com -a prog.asm` (CP/M `.COM`, ORG=0x0100)")
    lines.append("- **z88dk**: `zcc +cpm -clib=8080 -m8080 -compiler=sccz80 -SO3 -O3 -create-app prog.c`")
    lines.append("  with the BDOS region (0x0000-0x00FF) stubbed out by the runner so the CP/M crt0 returns from `BDOS` calls harmlessly.")
    lines.append("")
    runtime_lines, runtime_failed = run_runtime_benchmarks(args.verbose)
    lines.extend(runtime_lines)
    x80 = find_x80cc()
    kernel_lines, kernel_failed = run_x80_kernels(x80)
    lines.extend(kernel_lines)
    complex_lines, complex_failed = run_complex_benchmarks(x80)
    lines.extend(complex_lines)
    lines.append("## Reproducing")
    lines.append("")
    lines.append("```")
    lines.append("python tests/benchmarks/run_benchmarks.py")
    lines.append("```")
    lines.append("")
    REPORT.write_text("\n".join(lines), encoding="utf-8")
    print(f"\nWrote {REPORT}")

    return 1 if fail or runtime_failed or kernel_failed or complex_failed else 0


if __name__ == "__main__":
    sys.exit(main())
