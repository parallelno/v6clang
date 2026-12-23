/* LZ4 block decoder for the Vector-06C RAM-disk window. */
#include "lz4_payload.h"

#define WINDOW ((volatile unsigned char *)0xA000u)
#define WINDOW_SIZE 0x4000u

static void select_window(unsigned char mode) {
#ifdef __V6CLANG__
    __builtin_v6clang_out(0x10, mode);
#else
    __asm__ volatile("OUT (10H),A" : : "a"(mode) : "memory");
#endif
}

/* 0xffff cannot be a valid length in the 16 KiB output window. */
static unsigned extend_length(const unsigned char **src,
                              const unsigned char *end, unsigned len) {
    unsigned char extra;
    do {
        if (*src == end || len > WINDOW_SIZE)
            return 0xffffu;
        extra = *(*src)++;
        len += extra;
    } while (extra == 255);
    return len;
}

static int unpack_block(const unsigned char *src, unsigned size) {
    const unsigned char *end = src + size;
    volatile unsigned char *dst = WINDOW;
    volatile unsigned char *limit = WINDOW + WINDOW_SIZE;
    while (src != end) {
        unsigned char token = *src++;
        unsigned literals = token >> 4;
        unsigned length;
        unsigned offset;
        volatile unsigned char *match;
        if (literals == 15)
            literals = extend_length(&src, end, literals);
        if (literals > (unsigned)(end - src) || literals > (unsigned)(limit - dst))
            return 0;
        while (literals--)
            *dst++ = *src++;
        if (src == end)
            return dst == limit;
        if (end - src < 2)
            return 0;
        offset = (unsigned)src[0] | ((unsigned)src[1] << 8);
        src += 2;
        if (!offset || offset > (unsigned)(dst - WINDOW))
            return 0;
        length = token & 15;
        if (length == 15)
            length = extend_length(&src, end, length);
        if (length > WINDOW_SIZE || length + 4 > (unsigned)(limit - dst))
            return 0;
        match = dst - offset;
        length += 4;
        do {
            *dst++ = *match++;
        } while (--length);
    }
    return 0;
}

int k_none(void) { return 0; }

int k_lz4_unpack(void) {
    unsigned char bank;
    for (bank = 0; bank < 4; ++bank) {
        int ok;
        select_window(0x20 | bank);
        ok = unpack_block(lz4_blocks[bank], lz4_sizes[bank]);
        select_window(0);
        if (!ok)
            return 1;
    }
    return 0;
}

int main(void) { return KERNEL(); }
