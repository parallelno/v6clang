"""Compile small C regressions and check the returned word on the host."""

from pathlib import Path
from tempfile import TemporaryDirectory

from benchmarks.run_benchmarks import V6CLANG_CLANG, run_checked, run_kernel_rom


CASES = {
    "arithmetic_periods": (0, """
        volatile unsigned trace[99];
        static const unsigned expected[] = {%s};
        static const unsigned wrapped[] = {%s};
        __attribute__((noinline)) void fill(void) {
            for (unsigned i = 157; i < 256; ++i)
                trace[i-157] = i*i / (i %% 10 + 1);
        }
        int main(void) {
            volatile unsigned sum = 0;
            for (unsigned i = 1; i < 100; ++i)
                sum += i * i / (i %% 7 + 1);
            if (sum != 0xe5e1) return 1;
            fill();
            for (unsigned j = 0; j < 99; ++j)
                if (trace[j] != expected[j]) return 2;
            for (unsigned i = 230; i < 275; ++i)
                trace[i-230] = (unsigned char)i %% 3;
            for (unsigned j = 0; j < 45; ++j)
                if (trace[j] != wrapped[j]) return 3;
            return 0;
        }
    """ % (
        ",".join(str(i*i // (i%10 + 1)) for i in range(157, 256)),
        ",".join(str((i & 255) % 3) for i in range(230, 275)))),
    "small_divisor": (0, """
        __attribute__((noinline)) unsigned divide(unsigned n, unsigned d) {
            return n / ((d & 127) + 1);
        }
        __attribute__((noinline)) unsigned wide(unsigned n, unsigned d) {
            return n / ((d & 255) + 1);
        }
        int main(void) {
            if (divide(65535, 0) != 65535 || divide(65535, 127) != 511 ||
                divide(32768, 126) != 258 || divide(65025, 9) != 6502) return 1;
            if (wide(65535, 128) != 508 || wide(65535, 254) != 257 ||
                wide(65535, 255) != 255) return 2;
            return __udivhi3(42, 0) != 65535 || __umodhi3(42, 0) != 0;
        }
    """),
    "page_windows": (0, """
        typedef unsigned char byte;
        struct Record { byte a, b; unsigned x, y; };
        __attribute__((noinline)) volatile byte *fill(byte n, byte enabled) {
            volatile byte *p = (volatile byte *)0x6000 + (n & 127) * 32;
            if (enabled)
                for (unsigned i = 0; i < 32; ++i)
                    *p++ = n + i;
            return p;
        }
        __attribute__((noinline)) unsigned tile_sum(byte n) {
            volatile byte *p = (volatile byte *)0x6000 + (n & 127) * 32;
            unsigned sum = 0;
            for (unsigned i = 0; i < 32; ++i) sum += p[i];
            return sum;
        }
        __attribute__((noinline)) void write_records(unsigned value) {
            volatile struct Record *records = (volatile struct Record *)0x7000;
            for (unsigned i = 0; i < 28; ++i) {
                records[i].a = value;
                records[i].y = value;
            }
        }
        int main(void) {
            volatile byte *tiles = (volatile byte *)0x6000;
            volatile struct Record *p = (volatile struct Record *)0x70a8;
            write_records(0x815a);
            for (unsigned i = 28; i; --i) {
                --p;
                if (p->a != 0x5a || p->y != 0x815a) return 1;
            }
            if (fill(7, 0) != tiles + 224) return 2;
            for (unsigned i = 0; i < 128; ++i)
                if (fill(i, 1) != tiles + (i+1)*32) return 3;
            for (unsigned i = 4096; i; --i) {
                unsigned k = i - 1;
                if (tiles[k] != (k >> 5) + (k & 31)) return 4;
            }
            for (unsigned i = 0; i < 128; ++i)
                if (tile_sum(i) != i*32 + 496) return 5;
            return p->a != 0x5a;
        }
    """),
    "page_subobjects": (0, """
        typedef unsigned char byte;
        volatile byte halves[2][128] __attribute__((aligned(256)));
        volatile unsigned banks[2][64] __attribute__((aligned(256)));
        __attribute__((noinline)) unsigned put(byte i, unsigned value) {
            halves[1][i & 127] = i;
            halves[0][17 + (i & 31)] = i;
            banks[1][i & 63] = value;
            return value;
        }
        int main(void) {
            halves[0][16] = halves[0][49] = 0xaa;
            banks[0][63] = 0xbbcc;
            for (unsigned i = 0; i < 256; ++i)
                if (put(i, 0x5100u + i) != 0x5100u + i) return 1;
            for (unsigned i = 0; i < 128; ++i)
                if (halves[1][i] != 128 + i) return 2;
            for (unsigned i = 0; i < 64; ++i)
                if (banks[1][i] != 0x51c0u + i) return 3;
            for (unsigned i = 0; i < 32; ++i)
                if (halves[0][17 + i] != 224 + i) return 4;
            return halves[0][16] != 0xaa || halves[0][49] != 0xaa ||
                   banks[0][63] != 0xbbcc;
        }
    """),
    "volatile_sum_live_low_byte": (20100, """
        int main(void) {
            volatile int total = 0;
            for (int i = 1; i <= 200; ++i)
                total += i;
            return total;
        }
    """),
    "guarded_period": (0, """
        volatile unsigned trace[45];
        __attribute__((noinline)) unsigned run(unsigned n) {
            volatile unsigned sum = 0;
            for (unsigned i = 0; i < n; ++i)
                sum += i % 3 + 1;
            return sum;
        }
        int main(void) {
            if (run(0) || run(1) != 1 || run(11) != 21) return 1;
            volatile unsigned sum = 0;
            for (unsigned i = 210; i < 255; ++i)
                sum += i;
            if (sum != 10440) return 2;
            for (unsigned i = 210; i < 255; ++i)
                trace[i-210] = (i % 3 + 1) + (i & 7);
            for (unsigned i = 0; i < 45; ++i)
                if (trace[i] != 1 + (i % 3) + ((i + 2) & 7)) return 3;
            return 0;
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
