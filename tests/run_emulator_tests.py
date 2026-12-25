"""Compile small C regressions and check the returned word on the host."""

from pathlib import Path
from tempfile import TemporaryDirectory

from benchmarks.run_benchmarks import V6CLANG_CLANG, run_checked, run_kernel_rom


CASES = {
    "volatile_sum_live_low_byte": (20100, """
        int main(void) {
            volatile int total = 0;
            for (int i = 1; i <= 200; ++i)
                total += i;
            return total;
        }
    """),
    "page_offsets": (0, """
        volatile unsigned words[256] __attribute__((aligned(256)));
        volatile unsigned char bytes[256] __attribute__((aligned(256)));
        __attribute__((noinline)) unsigned check(unsigned char i) {
            return words[i & 127] != (0x3100u + (i & 127)) ||
                   words[i] != (0x3100u + i) ||
                   bytes[i & 31] != (unsigned char)(7 + (i & 31));
        }
        int main(void) {
            for (unsigned i = 0; i < 256; ++i) {
                words[i] = 0x3100u + i;
                bytes[i] = (unsigned char)(7 + i);
            }
            for (unsigned i = 0; i < 256; ++i)
                if (check(i)) return i + 1;
            return 0;
        }
    """),
    "volatile_word": (123, """
        volatile unsigned v = 7;
        __attribute__((noinline)) unsigned f(unsigned unused, unsigned x) {
            v = x;
            return v + x;
        }
        int main(void) { f(1, 123); return v; }
    """),
    "word_equal": (1, """
        volatile unsigned v = 7, r = 246;
        int main(void) {
            unsigned x = r;
            return v == 123 && x == 246 ? 0 : 1;
        }
    """),
    "word_not_equal": (11, """
        volatile unsigned a = 0x1207, b = 0x127b, c = 0x1307;
        int main(void) {
            unsigned x = a;
            return (x != b) | ((x != c) << 1) | ((x != a) << 2) | ((x == a) << 3);
        }
    """),
}


def main():
    with TemporaryDirectory() as temp:
        for name, (expected, source) in CASES.items():
            path = Path(temp) / f"{name}.c"
            path.write_text(source, encoding="ascii")
            for opt in ("-O0", "-O1", "-O2", "-O3", "-Os"):
                rom = path.with_name(f"{name}{opt}.rom")
                run_checked([str(V6CLANG_CLANG), "-target", "i8080-unknown-v6clang",
                             opt, str(path), "-o", str(rom)])
                run_kernel_rom(rom, expected=expected)
                print(f"{name} {opt}: PASS")


if __name__ == "__main__":
    main()
