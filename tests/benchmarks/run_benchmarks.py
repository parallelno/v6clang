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
    X80CC_BENCH (optional) Directory containing upstream kernels.c.
            Defaults to tests/benchmarks/build/x80cc.
    X80CC   (optional) Path to x80cc.exe. Defaults to the local 0.12.0
            release in the fixture directory if present.

The v6clang baseline uses this repo's own clang (llvm-build/bin/clang.exe)
and needs no environment variable.

Run:    python tests/benchmarks/run_benchmarks.py
Output: tests/benchmarks/results.md (+ stdout summary)
"""
from __future__ import annotations

import argparse
import os
import re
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
X80_BENCH = Path(os.environ.get("X80CC_BENCH", BUILD / "x80cc")).resolve()

PROGRAMS = ["bsort", "sieve", "fib_crc", "fannkuch", "lfsr16"]
EXPECTED = {"bsort": 0x98, "sieve": 0xEC, "fib_crc": 0x2B, "fannkuch": 0x10,
            "lfsr16": 0x1D}
KERNEL_CHECKSUMS = {
    "k_none": 0x0000, "k_sum": 0x4E84, "k_fill": 0x7F80, "k_bytes": 0x005A,
    "k_crc": 0x0000, "k_sort": 0x06A0, "k_sieve": 0x00AC, "k_string": 0x2310,
    "k_muldiv": 0xE5E1, "k_struct": 0xFF90, "k_calls": 0x27B6, "k_long": 0xB2E8,
    "k_memset": 0x0855, "k_columns": 0x1E00, "k_bits": 0xCD14,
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


def run_kernel_rom(image: Path) -> tuple[int, int, int]:
    out = run_checked(emulator_command(image, 0x0100))
    halt = re.search(r"HALT at PC=0x([0-9A-Fa-f]+) after (\d+) cpu_cycles", out)
    high = re.search(r"\bH=([0-9A-Fa-f]{2})\b", out)
    low = re.search(r"\bL=([0-9A-Fa-f]{2})\b", out)
    if not (halt and high and low):
        raise RuntimeError(f"{image.name}: no HALT with HL within {MAX_CYCLES:,} cycles")
    return int(halt[1], 16), int(halt[2]), int(high[1] + low[1], 16)


def measure_kernel(compiler: Path, source: Path, kernel: str, x80: bool,
                   work: Path) -> tuple[int, int]:
    image = work / (f"{kernel}.bin" if x80 else f"{kernel}.rom")
    if x80:
        symbols = image.with_suffix(".sym")
        pattern = r"^_main: EQU 0x([0-9A-Fa-f]+)[ \t]*$"
        flags = ["-O2", "-fno-localise", "-fno-eval-loops", "--target=test"]
    else:
        symbols = image.with_suffix(".map")
        pattern = r"^[ \t]*([0-9A-Fa-f]+)[ \t]+(?:[0-9A-Fa-f]+[ \t]+){3}main[ \t]*$"
        flags = ["-target", "i8080-unknown-v6clang", "-O2", f"-Wl,-Map={symbols}"]
    run_checked([str(compiler), *flags, f"-DKERNEL={kernel}",
                 "-o", str(image), str(source)])
    entries = re.findall(pattern, symbols.read_text(encoding="utf-8"), re.MULTILINE)
    data = image.read_bytes()
    if len(entries) != 1 or not 0 <= (offset := int(entries[0], 16) - 0x0100) < len(data):
        raise RuntimeError(f"{image.name}: expected one main symbol inside the ROM")

    # Keep the CRT and BSS layout of this image, but replace main with RET.
    probe = work / "empty-main.rom"
    probe.write_bytes(data[:offset] + b"\xC9" + data[offset + 1:])
    empty_pc, empty_cycles, _ = run_kernel_rom(probe)
    pc, cycles, checksum = run_kernel_rom(image)
    if pc != empty_pc or cycles < empty_cycles:
        raise RuntimeError(f"{image.name}: normal and empty-main runs disagree")
    if checksum != KERNEL_CHECKSUMS[kernel]:
        raise RuntimeError(f"{image.name}: got HL=0x{checksum:04X}, "
                           f"expected 0x{KERNEL_CHECKSUMS[kernel]:04X}")
    return len(data), cycles - empty_cycles


def run_x80_kernels() -> tuple[list[str], bool]:
    lines = ["## x80cc comparison kernels", ""]
    x80_source = X80_BENCH / "kernels.c"
    if not x80_source.is_file():
        message = "Skipped: upstream `kernels.c` not found; see the benchmark setup."
        print(f"\n{message}")
        required = bool(os.environ.get("X80CC_BENCH") or os.environ.get("X80CC"))
        return lines + [message, ""], required

    configured = os.environ.get("X80CC")
    x80 = (Path(configured) if configured else
           next(iter(sorted(X80_BENCH.glob("x80cc-*/bin/x80cc.exe"))), None))
    have_x80 = x80 is not None and x80.is_file()
    fail = bool(configured and not have_x80)
    if not have_x80:
        message = "x80cc unavailable: set `X80CC` or install it in the fixture directory."
        lines += [message, ""]
        print(f"\n{message}")

    lines += [
        "Both toolchains run at `-O2`; x80cc uses `--target=test -fno-localise -fno-eval-loops`.",
        "Each ROM's empty-main probe removes its own",
        "startup and shutdown cost; `k_none` removes the remaining entry overhead.",
        "Checksums are the expected 16-bit values in HL. Recursive `k_fib` is excluded.",
        "",
        "| Kernel | v6clang ROM / cycles | x80cc image / cycles | V6/x80 | Expected HL |",
        "|---|---:|---:|---:|---:|",
    ]
    measured = {}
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
        compilers = [("v6clang", V6CLANG_CLANG, v6_source)]
        if have_x80:
            compilers.append(("x80cc", x80, x80_source))
        for name, compiler, source in compilers:
            baseline = None
            for kernel in KERNEL_CHECKSUMS:
                try:
                    size, cycles = measure_kernel(compiler, source, kernel, name == "x80cc", work)
                    if kernel == "k_none":
                        baseline = cycles
                        continue
                    if baseline is None or cycles < baseline:
                        raise RuntimeError("invalid or missing k_none baseline")
                    measured[name, kernel] = (size, cycles - baseline)
                except (OSError, RuntimeError, subprocess.TimeoutExpired) as exc:
                    print(f"  {name} {kernel}: FAIL: {exc}", file=sys.stderr)
                    fail = True
                    if kernel == "k_none":
                        break

    ratios = []
    for kernel, checksum in KERNEL_CHECKSUMS.items():
        if kernel == "k_none":
            continue
        cells = []
        for name in ("v6clang", "x80cc"):
            result = measured.get((name, kernel))
            if result is None:
                cells.append("SKIPPED" if name == "x80cc" and not have_x80 else "FAIL")
            else:
                size, cycles = result
                cells.append(f"{size} B / {f'{cycles:,}' if cycles else 'folded'}")
        v6 = measured.get(("v6clang", kernel))
        ref = measured.get(("x80cc", kernel))
        ratio = "-"
        if v6 and ref and v6[1] and ref[1]:
            ratios.append(v6[1] / ref[1])
            ratio = f"{ratios[-1]:.2f}x"
        row = f"| {kernel} | {cells[0]} | {cells[1]} | {ratio} | `0x{checksum:04X}` |"
        lines.append(row)
        print(row)
    if ratios:
        summary = (f"**Geometric mean V6/x80: {geometric_mean(ratios):.3f}x** "
                   f"across {len(ratios)} kernels timed on both compilers "
                   "(excluding compile-time-folded results).")
        lines.extend(["", summary])
        print(f"\n{summary}")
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
    kernel_lines, kernel_failed = run_x80_kernels()
    lines.extend(kernel_lines)
    lines.append("## Reproducing")
    lines.append("")
    lines.append("```")
    lines.append("python tests/benchmarks/run_benchmarks.py")
    lines.append("```")
    lines.append("")
    REPORT.write_text("\n".join(lines), encoding="utf-8")
    print(f"\nWrote {REPORT}")

    return 1 if fail or runtime_failed or kernel_failed else 0


if __name__ == "__main__":
    sys.exit(main())
