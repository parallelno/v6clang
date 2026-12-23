/* Baseline 4:4:4 JPEG renderer for the Vector-06C's 256-pixel mode. */
#include "jpeg_payload.h"

typedef unsigned char byte;
typedef unsigned int word;

#ifdef __V6CLANG__
#define OUT(port, value) __builtin_v6clang_out(port, value)
#define STAGE __attribute__((noinline))
#else
#define OUT(port, value) __asm__ volatile("OUT (%1),A" : : "a"((byte)(value)), "n"(port) : "memory")
#define STAGE
#endif

#define WIDTH 48
#define HEIGHT 32
#define LEFT 104
#define TOP 112

struct Huffman {
    const byte *symbols;
    word first[16];
    byte count[16];
};

struct Component {
    byte quant, dc, ac;
    int predictor;
};

static struct Huffman huffman[4];
static struct Component component[3];
static const byte *quant[2];
static const byte *input;
static byte bits, available, bad, vertical_blocks;
static int coeff[64], temp[64];
static byte pixels[3][2][64];
static byte row_colors[8];

static const byte zigzag[64] = {
     0,  1,  8, 16,  9,  2,  3, 10, 17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63
};

/* round(32 * alpha(u) * cos((2*x+1)*u*pi/16)), alpha(0)=1/sqrt(2). */
static const signed char basis[8][8] = {
    {23, 31, 30, 27, 23, 18, 12,  6}, {23, 27, 12, -6,-23,-31,-30,-18},
    {23, 18,-12,-31,-23,  6, 30, 27}, {23,  6,-30,-18, 23, 27,-12,-31},
    {23, -6,-30, 18, 23,-27,-12, 31}, {23,-18,-12, 31,-23, -6, 30,-27},
    {23,-27, 12,  6,-23, 31,-30, 18}, {23,-31, 30,-27, 23,-18, 12, -6}
};

static byte clamp_byte(int value) {
    return value < 0 ? 0 : value > 255 ? 255 : (byte)value;
}

static STAGE int dot8(const int *row, const signed char *weights) {
    /* Split at the binary point to keep the products and accumulator 16-bit. */
    word integer = 0, fraction = 32;
    byte k;
    for (k = 0; k < 8; ++k)
        if (row[k]) {
            word weight = (word)weights[k];
            integer += (word)(row[k] >> 6) * weight;
            fraction += ((word)row[k] & 63u) * weight;
        }
    return (int)(integer + (word)((int)fraction >> 6));
}

static STAGE void inverse_dct(byte *out) {
    byte x, y;
    for (y = 0; y < 8; ++y)
        for (x = 0; x < 8; ++x)
            temp[x * 8 + y] = dot8(coeff + y * 8, basis[x]);
    for (x = 0; x < 8; ++x)
        for (y = 0; y < 8; ++y)
            out[y * 8 + x] = clamp_byte(dot8(temp + x * 8, basis[y]) + 128);
}

static STAGE byte next_bit(void) {
    byte value;
    if (!available) {
        if (input >= jpeg_data + sizeof(jpeg_data) - 1) {
            bad = 3;
            return 0;
        }
        bits = *input++;
        if (bits == 255 && *input++ != 0) {
            bad = 4;
            return 0;
        }
        available = 8;
    }
    value = bits >> 7;
    bits <<= 1;
    --available;
    return value;
}

static STAGE byte huff_value(const struct Huffman *table) {
    word code = 0;
    byte i;
    const byte *symbols = table->symbols;
    for (i = 0; i < 16; ++i) {
        word delta;
        code = (code << 1) | next_bit();
        delta = code - table->first[i];
        if (delta < table->count[i])
            return symbols[delta];
        symbols += table->count[i];
    }
    bad = 5;
    return 0;
}

static STAGE int receive(byte n) {
    word value = 0;
    byte i;
    if (n == 0)
        return 0;
    if (n > 11) {
        bad = 6;
        return 0;
    }
    for (i = 0; i < n; ++i)
        value = (value << 1) | next_bit();
    return value < (1u << (n - 1)) ? (int)value - (int)((1u << n) - 1) : (int)value;
}

static STAGE int decode_block(byte channel, byte block) {
    struct Component *c = &component[channel];
    const byte *q = quant[c->quant];
    byte k;
    for (k = 0; k < 64; ++k)
        coeff[k] = 0;
    c->predictor += receive(huff_value(&huffman[c->dc]));
    coeff[0] = c->predictor * q[0];
    k = 1;
    while (k < 64 && !bad) {
        byte symbol = huff_value(&huffman[c->ac]);
        if (!symbol)
            break;
        k += symbol >> 4;
        if (k >= 64)
            return 0;
        coeff[zigzag[k]] = receive(symbol & 15) * q[k];
        ++k;
    }
    if (bad)
        return 0;
    inverse_dct(pixels[channel][block]);
    return 1;
}

static word be16(const byte *p) {
    return ((word)p[0] << 8) | p[1];
}

static STAGE int read_headers(void) {
    const byte *p = jpeg_data + 2;
    const byte *end = jpeg_data + sizeof(jpeg_data);
    byte i;
    if (be16(jpeg_data) != 0xffd8u)
        return 0;
    while (end - p >= 4 && *p == 255) {
        byte marker = p[1];
        word size = be16(p + 2);
        const byte *next;
        p += 2;
        if (size < 2 || size > (word)(end - p))
            return 0;
        next = p + size;
        p += 2;
        if (marker == 0xdb) {
            while (next - p >= 65 && *p < 2) {
                byte id = *p++;
                quant[id] = p;
                p += 64;
            }
            if (p != next)
                return 0;
        } else if (marker == 0xc4) {
            while (next - p >= 17) {
                byte id = *p++;
                struct Huffman *table;
                word code = 0, total = 0;
                if (id & 0xee)
                    return 0;
                table = &huffman[(id >> 3) | (id & 1)];
                for (i = 0; i < 16; ++i) {
                    table->first[i] = code;
                    table->count[i] = p[i];
                    total += p[i];
                    code = (code + p[i]) << 1;
                }
                p += 16;
                if (!total || total > 256 || total > (word)(next - p))
                    return 0;
                table->symbols = p;
                p += total;
            }
            if (p != next)
                return 0;
        } else if (marker == 0xc0) {
            if (size != 17 || p[0] != 8 || be16(p + 1) != HEIGHT ||
                be16(p + 3) != WIDTH || p[5] != 3)
                return 0;
            for (i = 0; i < 3; ++i) {
                const byte *c = p + 6 + 3 * i;
                if (c[0] != i + 1 || (c[1] != 0x11 && c[1] != 0x12) ||
                    c[1] != p[7] || c[2] >= 2)
                    return 0;
                component[i].quant = c[2];
            }
            vertical_blocks = p[7] & 15;
        } else if (marker == 0xda) {
            if (!vertical_blocks || size != 12 || p[0] != 3 ||
                p[7] != 0 || p[8] != 63 || p[9] != 0)
                return 0;
            for (i = 0; i < 3; ++i) {
                byte selector = p[2 + 2 * i];
                struct Component *c = &component[i];
                c->dc = selector >> 4;
                c->ac = (selector & 15) + 2;
                if (p[1 + 2 * i] != i + 1 || (selector & 0xee) ||
                    !huffman[c->dc].symbols || !huffman[c->ac].symbols || !quant[c->quant])
                    return 0;
            }
            input = next;
            return 1;
        }
        p = next;
    }
    return 0;
}

static STAGE byte color_index(byte y, byte cb, byte cr) {
    int u = cb - 128, v = cr - 128;
    byte r = clamp_byte(y + ((90 * v) >> 6));
    byte g = clamp_byte(y - ((22 * u + 46 * v) >> 6));
    byte b = clamp_byte(y + ((113 * u) >> 6));
    byte peak = r > g ? r : g;
    byte threshold;
    if (b > peak)
        peak = b;
    if (peak < 36)
        return 0;
    threshold = peak >> 1;
    return (byte)((r >= threshold ? 1 : 0) | (g >= threshold ? 2 : 0) |
                  (b >= threshold ? 4 : 0) | (peak >= 160 ? 8 : 0));
}

static STAGE void draw_plane(word address, byte mask) {
    byte col, value = 0;
    for (col = 0; col < 8; ++col)
        value = (value << 1) | ((row_colors[col] & mask) != 0);
    *(volatile byte *)address = value;
}

static STAGE void draw_block(byte bx, byte by, byte block) {
    byte row, col;
    word address = ((word)(LEFT / 8 + bx) << 8) + (255 - TOP - by * 8);
    for (row = 0; row < 8; ++row) {
        for (col = 0; col < 8; ++col) {
            byte pos = row * 8 + col;
            row_colors[col] = color_index(pixels[0][block][pos], pixels[1][block][pos],
                                          pixels[2][block][pos]);
        }
        draw_plane(0xe000u + address, 1);
        draw_plane(0xc000u + address, 2);
        draw_plane(0xa000u + address, 4);
        draw_plane(0x8000u + address, 8);
        --address;
    }
}

static void init_display(void) {
    static const byte palette[16] = {
        0x00,0x04,0x20,0x24,0x80,0x84,0xa0,0xa4,
        0x00,0x07,0x38,0x3f,0xc0,0xc7,0xf8,0xff
    };
    word i;
    byte color = 15;
    OUT(0, 0x80);
    OUT(3, 0xff);
    for (i = 0; i < 0x8000u; ++i)
        *(volatile byte *)(0x8000u + i) = 0;
    do {
        byte value = palette[color];
        OUT(2, color);
        /* A full raster period crosses the border, where port 2 selects the
         * palette entry. The active area is index zero; set that entry last. */
        for (i = 0; i < 3000; ++i)
            OUT(12, value);
    } while (color--);
}

int k_none(void) { return 0; }

static STAGE int draw_mcu(byte x, byte y) {
    byte channel, block;
    for (channel = 0; channel < 3; ++channel)
        for (block = 0; block < vertical_blocks; ++block)
            if (!decode_block(channel, block))
                return bad ? bad : 2;
    for (block = 0; block < vertical_blocks; ++block)
        draw_block(x, y + block, block);
    return 0;
}

int k_jpeg_unpack(void) {
    byte x = 0, y = 0;
    word settle, remaining;
    if (!read_headers())
        return 1;
    init_display();
    remaining = (WIDTH / 8) * (HEIGHT / 8);
    do {
        int status = draw_mcu(x, y);
        if (status)
            return status;
        if (++x == WIDTH / 8) {
            x = 0;
            y += vertical_blocks;
        }
        remaining -= vertical_blocks;
    } while (remaining);
    /* Let a complete raster scan see the last block before the emulator halts. */
    for (settle = 0; settle < 20000u; ++settle)
        (void)*(volatile byte *)0x8000u;
    return 0;
}

int main(void) { return KERNEL(); }
