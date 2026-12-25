/* kernels.c -- the programs x80cc is measured on against other compilers for the 8080.
 *
 * SPDX-License-Identifier: CC0-1.0
 * To the extent possible under law, the author has waived all copyright and related rights to this
 * file: use it for anything, no permission or credit needed
 * (https://creativecommons.org/publicdomain/zero/1.0/). This is about this file alone.
 *
 * Each kernel is a function computing a checksum of its own work, and nothing else: no library
 * calls, no input or output, nothing either compiler has to provide beyond the language. main
 * calls the one named by KERNEL and returns its result, so a run ends with the checksum in HL
 * and the two compilers' answers can be compared before their speeds are.
 *
 * Written the way a program for this machine is written -- bytes where bytes will do, arrays
 * walked by index, small helper functions -- rather than to flatter either compiler. The mix is
 * deliberate: loops over int, byte arithmetic, memory walked through pointers, calls with several
 * arguments, a recursion, long arithmetic, multiplication and division by the runtime.
 *
 * c8080 gives its functions static frames by default and rejects recursion in them -- in every
 * function that can reach a recursive one, main included, whose declaration its runtime fixes. So
 * the recursive kernel is built by c8080 with -S, which gives every function a real stack, and the
 * others in its default mode. REC marks the recursive functions for readers of this file. x80cc
 * decides where frames go for itself, from the call graph.
 */
#ifdef __C8080_COMPILER
#define REC __stack
#else
#define REC
#endif

unsigned char buf[256];
int arr[32];
unsigned char flags[1024];
const char text[] = "The quick brown fox jumps over the lazy dog, twice over the lazy dog.";

struct Point {
    int x, y;
    unsigned char color;
};
struct Point points[16];

/* Integer loop: a running total. */
int k_sum(void) {
    volatile int t = 0;
    for (int i = 1; i <= 200; i++) t += i;
    return t;
}

/* Filling a buffer and reading it back. */
int k_fill(void) {
    for (int i = 0; i < 256; i++) buf[i] = (unsigned char)i;
    int s = 0;
    for (int i = 0; i < 256; i++) s += buf[i];
    return s;
}

/* Every kernel runs on its own, so the ones that read the buffer fill it first. */
static void fill_buf(void) {
    unsigned char v = 1;
    for (int i = 0; i < 256; i++) {
        buf[i] = v;
        v = (unsigned char)(v * 5 + 3);
    }
}

/* Byte arithmetic: a rotating XOR over a buffer. */
int k_bytes(void) {
    fill_buf();
    unsigned char x = 0x5A;
    for (int i = 0; i < 256; i++) {
        x ^= buf[i];
        x = (unsigned char)((x << 1) | (x >> 7));
    }
    return x;
}

/* A bitwise CRC-8 over a buffer: shifts, tests and XORs on bytes. */
int k_crc(void) {
    fill_buf();
    unsigned char crc = 0;
    for (int i = 0; i < 64; i++) {
        crc ^= buf[i];
        for (unsigned char b = 0; b < 8; b++) {
            if (crc & 0x80)
                crc = (unsigned char)((crc << 1) ^ 0x07);
            else
                crc = (unsigned char)(crc << 1);
        }
    }
    return crc;
}

/* Bubble sort of int, from a linear congruential sequence. */
int k_sort(void) {
    unsigned int seed = 12345;
    for (int i = 0; i < 32; i++) {
        seed = seed * 25173u + 13849u;
        arr[i] = (int)(seed >> 4);
    }
    for (int i = 0; i < 31; i++)
        for (int j = 0; j < 31 - i; j++)
            if (arr[j] > arr[j + 1]) {
                int t = arr[j];
                arr[j] = arr[j + 1];
                arr[j + 1] = t;
            }
    return arr[0] ^ arr[15] ^ arr[31];
}

/* The sieve of Eratosthenes over a byte array. */
int k_sieve(void) {
    for (int i = 0; i < 1024; i++) flags[i] = 1;
    int count = 0;
    for (int i = 2; i < 1024; i++)
        if (flags[i]) {
            count++;
            for (int j = i + i; j < 1024; j += i) flags[j] = 0;
        }
    return count;
}

/* String scanning through a pointer. */
static int length(const char *s) {
    const char *p = s;
    while (*p) p++;
    return (int)(p - s);
}

/* Multiplication and division by the runtime. */
int k_muldiv(void) {
    volatile unsigned int s = 0;
    for (unsigned int i = 1; i < 100; i++) s += i * i / (i % 7 + 1);
    return (int)s;
}

/* Structures in an array. */
int k_struct(void) {
    for (int i = 0; i < 16; i++) {
        points[i].x = i * 3;
        points[i].y = 40 - i;
        points[i].color = (unsigned char)(i & 7);
    }
    int s = 0;
    for (int i = 0; i < 16; i++)
        if (points[i].color != 0) s += points[i].x - points[i].y;
    return s;
}

/* Calls with several arguments: what the calling convention costs. */
static int clamp(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
static unsigned char mix(unsigned char a, unsigned char b, unsigned char c) {
    return (unsigned char)(a + b * 2 + c);
}

int k_calls(void) {
    int s = 0;
    for (int i = -50; i < 150; i++) s += clamp(i, 0, 100);
    unsigned char m = 0;
    for (int i = 0; i < 100; i++) m = mix(m, (unsigned char)i, 3);
    return s + m;
}

/* A recursion. */
static int REC fib(int n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }

int REC k_fib(void) { return fib(15); }

/* The loops of a real program's screen routines (c8080's Color Lines, examples/c8080), which
 * the kernels above missed: memory filled through a pointer and a sixteen-bit count, the way
 * memset is written. */
static void fill_mem(unsigned char *p, unsigned char c, unsigned n) {
    while (n--) *p++ = c;
}

int k_memset(void) {
    fill_mem(flags, 0x5A, sizeof(flags));
    fill_mem(flags + 100, 7, 300);
    int s = 0;
    for (int i = 0; i < 1024; i += 32) s += flags[i];
    return s;
}

/* Two pointers a column of video memory (256 bytes) apart at each step, and before each byte a
 * write to a device register at a fixed address: the Specialist's colour port. The rows are
 * visited in the scattered order e = 5e + 1. */
#define PORT (*(volatile unsigned char *)0xF802)
unsigned char screen[1024];

int k_columns(void) {
    for (int i = 0; i < 1024; i++) flags[i] = (unsigned char)(i * 7);
    unsigned char e = 0;
    do {
        e = (unsigned char)(e * 5 + 1);
        const unsigned char *c = flags + e;
        unsigned char *p = screen + e;
        for (unsigned char i = 4; i; i--) {
            PORT = *c;
            *p = (unsigned char)(*p + *c);
            c += 256;
            p += 256;
        }
    } while (e != 0);
    int s = PORT;
    for (int i = 0; i < 1024; i += 16) s += screen[i];
    return s;
}

/* A bit reader over bytes, most significant bit first, its state in static variables: what
 * a decompressor (MegaLZ, LZ77) is made of. */
static const unsigned char *bit_src;
static unsigned char bit_buf, bit_left;

static unsigned char get_bit(void) {
    if (!bit_left) {
        bit_buf = *bit_src++;
        bit_left = 8;
    }
    unsigned char b = bit_buf >> 7;
    bit_buf <<= 1;
    bit_left--;
    return b;
}

int k_bits(void) {
    bit_src = (const unsigned char *)text;
    bit_left = 0;
    int s = 0;
    for (int i = 0; i < 480; i++) s = get_bit() ? s + i : s ^ 0x55;
    return s;
}

/* Runtime input for the string, structure, arithmetic and register-pressure kernels. */
volatile unsigned char input = 1;

/* Strings: copied, measured, turned round in place and compared. */
static void copy(char *d, const char *s) {
    while ((*d++ = *s++) != 0) {}
}
static void reverse(char *s) {
    char *e = s + length(s);
    while (s < e) {
        char c = *s;
        *s++ = *--e;
        *e = c;
    }
}
static int order(const char *a, const char *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

int k_strings(void) {
    char *a = (char *)buf, *b = (char *)buf + 128;
    unsigned s = 0;
    for (unsigned char i = 0; i < 8; i++) {
        copy(a, text + (unsigned char)(input + i));
        copy(b, a);
        reverse(b);
        s = s * 3 + (unsigned)order(a, b);
        reverse(b);
        s += order(a, b) == 0 ? (unsigned)length(b) : 1000u;
    }
    return (int)s;
}

/* Structures through pointers: fields of both sizes read, changed and compared, whole ones
 * exchanged. */
static void move(struct Point *p, int dx, int dy) {
    p->x += dx;
    p->y -= dy;
    p->color ^= (unsigned char)dx;
}

int k_structs(void) {
    unsigned char v = input;
    for (unsigned char i = 0; i < 16; i++) {
        points[i].x = v;
        points[i].y = i;
        points[i].color = (unsigned char)(v >> 3);
        v = (unsigned char)(v * 5 + 3);
    }
    for (unsigned char i = 0; i < 16; i++) move(&points[i], i, points[15 - i].color);
    for (unsigned char i = 0; i < 15; i++) {
        struct Point *p;
        for (p = points; p < points + 15 - i; p++)
            if (p[0].x > p[1].x) {
                struct Point t;
                t = p[0];
                p[0] = p[1];
                p[1] = t;
            }
    }
    unsigned s = 0;
    for (unsigned char i = 0; i < 16; i++)
        s = s * 3 + (unsigned)(points[i].x ^ points[i].y) + points[i].color;
    return (int)s;
}

/* Thirty-two bits: shifts, exclusive ors, additions and comparisons, no multiplication. */
int k_longs(void) {
    unsigned long x = input, s = 0, top = 0;
    for (unsigned char i = 0; i < 64; i++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        s += x;
        if (x > top) top = x;
    }
    s ^= top;
    return (int)(unsigned)(s ^ (s >> 16));
}

/* Eight words and a count alive all the way round a loop, each needed at every step: a cipher's
 * round, additions, exclusive ors and rotations. */
#define ROL(v, n) ((unsigned)((v) << (n)) | ((v) >> (16 - (n))))
#define MIX(a, b, c, d)                                                                            \
    a += b; d ^= a; d = ROL(d, 8);                                                                 \
    c += d; b ^= c; b = ROL(b, 1)

int k_pressure(void) {
    unsigned a = input, b = a + 0x1234u, c = a ^ 0x5678u, d = a + 0x9ABCu;
    unsigned e = b ^ 0x0F0Fu, f = c + 0x3141u, g = d ^ 0x2718u, h = e + 0x1618u;
    for (unsigned char i = 0; i < 32; i++) {
        MIX(a, b, c, d);
        MIX(e, f, g, h);
        MIX(a, f, c, h);
        MIX(e, b, g, d);
        a += i;
    }
    return (int)(a ^ b ^ c ^ d ^ e ^ f ^ g ^ h);
}

/* Ordinary definitions: the compiler chooses the table layout. */
static const unsigned char wave[64] = {
    128,140,153,165,177,188,199,209,218,226,234,240,245,250,253,254,
    255,254,253,250,245,240,234,226,218,209,199,188,177,165,153,140,
    128,116,103,91,79,68,57,47,38,30,22,16,11,6,3,2,
    1,2,3,6,11,16,22,30,38,47,57,68,79,91,103,116
};
static const unsigned char ramp[64] = {
    0,8,16,24,32,40,48,56,64,72,80,88,96,104,112,120,
    128,136,144,152,160,168,176,184,192,200,208,216,224,232,240,248,
    255,247,239,231,223,215,207,199,191,183,175,167,159,151,143,135,
    127,119,111,103,95,87,79,71,63,55,47,39,31,23,15,7
};
static const unsigned periods[32] = {
    3822,3608,3405,3214,3034,2863,2703,2551,2408,2273,2145,2025,
    1911,1804,1703,1607,1517,1432,1351,1276,1204,1136,1073,1012,
    956,902,851,804,758,716,676,638
};

int k_lut_byte(void) {
    unsigned char phase = input;
    unsigned sum = 0;
    for (unsigned i = 0; i < 500; ++i) {
        sum += wave[phase & 63];
        phase += 13;
    }
    return (int)sum;
}

int k_lut_word(void) {
    unsigned char note = input;
    unsigned sum = 0;
    for (unsigned i = 0; i < 512; ++i) {
        sum += periods[note & 31] ^ i;
        note += 7;
    }
    return (int)sum;
}

int k_lut_shared(void) {
    unsigned char phase = input;
    unsigned sum = 0;
    for (unsigned i = 0; i < 512; ++i) {
        unsigned char x = phase & 63;
        sum += wave[x] ^ ramp[x];
        phase += 11;
    }
    return (int)sum;
}

int k_lut_mixed(void) {
    fill_buf();
    unsigned char phase = input;
    unsigned sum = 0;
    for (unsigned i = 0; i < 512; ++i) {
        unsigned char x = phase & 63;
        buf[x] += wave[x];
        sum += buf[x];
        phase += 5;
    }
    return (int)sum;
}

/* Fixed RAM addresses give both compilers the same page and plane layout. */
int k_page_lookup(void) {
    unsigned char *page = (unsigned char *)0x7B00;
    unsigned char index = input;
    for (unsigned i = 0; i < 256; ++i)
        page[i] = (unsigned char)(i * 5 + 3);
    unsigned sum = 0;
    for (unsigned i = 0; i < 192; ++i) {
        index = page[index];
        sum += index;
    }
    return (int)sum;
}

int k_page_word_lookup(void) {
    unsigned *words = (unsigned *)0x7000;
    unsigned char index = input;
    unsigned sum = 0;
    for (unsigned i = 0; i < 128; ++i)
        words[i] = i * 257u + 37;
    for (unsigned i = 0; i < 256; ++i) {
        index = (unsigned char)(index * 5 + 1);
        sum += words[index & 127] ^ i;
    }
    return (int)sum;
}

int k_page_word_store(void) {
    unsigned *words = (unsigned *)0x7000;
    unsigned char index = input;
    unsigned sum = 0;
    for (unsigned i = 0; i < 256; ++i) {
        index = (unsigned char)(index * 5 + 1);
        words[index & 127] = i * 251u + 13;
    }
    for (unsigned i = 0; i < 128; ++i)
        sum += words[i] ^ i;
    return (int)sum;
}

struct PageRecord {
    unsigned char height, skip;
    unsigned dest, src;
};

int k_page_records(void) {
    struct PageRecord *records = (struct PageRecord *)0x7000;
    unsigned char seed = input;
    unsigned sum = 0;
    for (unsigned i = 0; i < 28; ++i) {
        records[i].height = 8 - ((i + seed) & 7);
        records[i].skip = i & 7;
        records[i].dest = i * 257u + seed;
        records[i].src = i * 113u + 7;
    }
    for (unsigned i = 0; i < 28; ++i) {
        struct PageRecord *p = records + i;
        sum = sum * 3 + (p->dest ^ p->src) + p->height + p->skip;
    }
    return (int)sum;
}

int k_page_tiles(void) {
    unsigned char *tiles = (unsigned char *)0x6000;
    unsigned char tile = input;
    unsigned sum = 0;
    for (unsigned i = 0; i < 128; ++i)
        for (unsigned j = 0; j < 32; ++j)
            tiles[i * 32 + j] = (unsigned char)(i * 7 + j + 1);
    for (unsigned i = 0; i < 128; ++i) {
        const unsigned char *row = tiles + (tile & 127) * 32;
        for (unsigned j = 0; j < 32; ++j)
            sum += row[j] ^ i;
        tile += 37;
    }
    return (int)sum;
}

int k_plane_write(void) {
    volatile unsigned char *p = (volatile unsigned char *)0x8000;
    unsigned char v = input;
    for (unsigned char i = 0; i < 64; ++i, ++p) {
        p[0] = v;
        p[0x2000] = v;
        p[0x4000] = v;
        p[0x6000] = v;
        v += 3;
    }
    unsigned sum = 0;
    for (unsigned char i = 0; i < 64; ++i) {
        --p;
        sum += p[0] + p[0x2000] + p[0x4000] + p[0x6000];
    }
    return (int)sum;
}

static unsigned char copy_dst[512];

int k_copy_dynamic(void) {
    unsigned n = 256u + input;
    unsigned char *src = flags, *dst = copy_dst;
    for (unsigned i = 0; i < n; ++i)
        flags[i] = (unsigned char)(i + 7);
    unsigned remaining = n;
    while (remaining--)
        *dst++ = *src++;
    unsigned sum = 0;
    for (unsigned i = 0; i < n; ++i)
        sum += copy_dst[i];
    return (int)sum;
}

int k_delta8(void) {
    fill_buf();
    unsigned sum = 0;
    unsigned char prev = input;
    for (unsigned char i = 0; i < 192; ++i) {
        unsigned char x = buf[i];
        sum ^= (unsigned)x - prev;
        prev = x;
    }
    return (int)sum;
}

int k_carry_mask(void) {
    fill_buf();
    for (unsigned char i = 0; i < 192; ++i)
        buf[i] = (unsigned char)-(buf[i] < i);
    unsigned sum = 0;
    for (unsigned char i = 0; i < 192; ++i)
        sum += buf[i] & (unsigned char)(i + 13);
    return (int)sum;
}

int k_bitreader(void) {
    fill_buf();
    unsigned char bits = 0x80, pos = 0;
    unsigned sum = 0;
    for (unsigned i = 0; i < 512; ++i) {
        unsigned char bit = bits >> 7;
        bits <<= 1;
        if (!bits) {
            unsigned char next = buf[pos++];
            bit = next >> 7;
            bits = (unsigned char)((next << 1) | 1);
        }
        if (bit) sum += i;
    }
    return (int)sum;
}

int k_state_dispatch(void) {
    fill_buf();
    unsigned state = input;
    for (unsigned char i = 0; i < 192; ++i) {
        switch (buf[i] & 7) {
        case 0: state += i; break;
        case 1: state ^= 0xA55Au; break;
        case 2: state += 37; break;
        case 3: state >>= 1; break;
        case 4: state -= i; break;
        case 5: state ^= i; break;
        case 6: state <<= 1; break;
        default: ++state; break;
        }
    }
    return (int)state;
}

int k_none(void) { return 0; }

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    return KERNEL();
}
